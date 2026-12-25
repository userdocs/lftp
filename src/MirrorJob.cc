/*
 * lftp - file transfer program
 *
 * Copyright (c) 1996-2017 by Alexander V. Lukyanov (lav@yars.free.net)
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

#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <assert.h>
#include <c-ctype.h>
#include <mbswidth.h>
#include "MirrorJob.h"
#include "CmdExec.h"
#include "rmJob.h"
#include "mvJob.h"
#include "ChmodJob.h"
#include "mkdirJob.h"
#include "misc.h"
#include "plural.h"
#include "FindJob.h"
#include "url.h"
#include "DummyProto.h"
#include "CopyJob.h"
#include "pgetJob.h"
#include "log.h"

#define set_state(s) do { state=(s); \
   Log::global->Format(11,"mirror(%p) enters state %s\n", this, #s); } while(0)
#define waiting_num waiting.count()
#define transfer_count root_mirror->root_transfer_count

// Control characters are those below 0x20 and 0x7f.
static bool has_control_char(const char *s)
{
   while(*s)
      if(c_iscntrl(*s++))
	 return true;
   return false;
}
// Removes from the set the entries of these names and what is below them.
static void remove_trees(FileSet *set,const FileSet *names)
{
   if(!set)
      return;
   set->rewind();
   for(FileInfo *file=set->curr(); file; file=set->next())
   {
      xstring path;
      path.set(file->name);
      for(;;)
      {
	 if(names->FindByName(path))
	 {
	    set->SubtractCurr();
	    break;
	 }
	 const char *slash=strrchr(path,'/');
	 if(!slash)
	    break;
	 path.truncate(slash-path.get());
      }
   }
}

// The same by base name, for --flat. Base names are kept as the listing of the
// target has them (listing_name).
static void remove_base_names(FileSet *set,const FileSet *names)
{
   if(!set || !names)
      return;
   set->rewind();
   for(FileInfo *file=set->curr(); file; file=set->next())
      if(names->FindByName(listing_name(basename_ptr(file->name))))
	 set->SubtractCurr();
}

// The only writer of the script. lftp syntax cannot quote a line break, so a
// name with one would end the command and start another one. A line with any
// control character is left out.
void MirrorJob::ScriptLine(const char *line)
{
   const bool omit=has_control_char(line);
   fprintf(script,"%s\n",omit?
      "# mirror: a command is omitted here: a name holds a control character":line);
   // No half of a line may stay in the buffer: what is written to standard
   // error would come before the rest, when that is the same file.
   fflush(script);
   if(omit)
   {
      eprintf("mirror: %s\n",_("a name holds a control character, a command is omitted from the script"));
      root_mirror->script_error_count++;
   }
}

static bool is_file_of(const struct stat& s,FILE *f)
{
   struct stat o;
   return fstat(fileno(f),&o)==0 && s.st_dev==o.st_dev && s.st_ino==o.st_ino;
}

// Messages of mirror may go to the script's stream: with --script=- and
// --log=-, or a file name which means standard output or error. There every
// message is a comment, so that no name in it runs a command.
bool MirrorJob::ScriptIsOn(FILE *f) const
{
   struct stat s;
   return script && fstat(fileno(script),&s)==0 && is_file_of(s,f);
}

// Hides Job::eprintf, for the messages of mirror itself.
void MirrorJob::eprintf(const char *fmt,...)
{
   va_list v;
   va_start(v,fmt);
   xstring text;
   text.vsetf(fmt,v);
   va_end(v);
   // Job::eprintf clears the status line and the prompt first.
   if(!ScriptIsOn(stderr))
   {
      Job::eprintf("%s",text.get());
      return;
   }
   text.chomp();
   Job::eprintf("# %s\n",printable(text).get());
}

xstring& MirrorJob::FormatStatus(xstring& s,int v,const char *tab)
{
   if(Done())
      goto final;

   switch(state)
   {
   case(INITIAL_STATE):
   case(FINISHING):
   case(DONE):
   case(WAITING_FOR_TRANSFER):
   case(TARGET_REMOVE_OLD):
   case(TARGET_REMOVE_OLD_FIRST):
   case(TARGET_CHMOD):
   case(TARGET_MKDIR):
   case(SOURCE_REMOVING_SAME):
   case(LAST_EXEC):
      break;

   case(ASKING_TARGET):
      if(ask_session)
	 s.appendf("\t[%s]\n",ask_session->CurrentStatus());
      break;

   case(MAKE_TARGET_DIR):
      s.appendf("\tmkdir `%s' [%s]\n",printable(target_dir).get(),target_session->CurrentStatus());
      break;

   case(CHANGING_DIR_LINKS):
      s.appendf("\tcd `%s' [%s]\n",printable(target_dir).get(),link_session->CurrentStatus());
      break;

   case(GETTING_LINK_LIST):
      if(link_list_info)
	 s.appendf("\t%s\n",link_list_info->Status());
      break;

   case(CHANGING_DIR_SOURCE):
   case(CHANGING_DIR_TARGET):
      if(target_session->IsOpen())
	 s.appendf("\tcd `%s' [%s]\n",printable(target_dir).get(),target_session->CurrentStatus());
      if(source_session->IsOpen())
	 s.appendf("\tcd `%s' [%s]\n",printable(source_dir).get(),source_session->CurrentStatus());
      break;

   case(GETTING_LIST_INFO):
      if(target_list_info)
      {
	 if(target_relative_dir)
	    s.appendf("\t%s: %s\n",printable(target_relative_dir).get(),target_list_info->Status());
	 else
	    s.appendf("\t%s\n",target_list_info->Status());
      }
      if(source_list_info)
      {
	 if(source_relative_dir)
	    s.appendf("\t%s: %s\n",printable(source_relative_dir).get(),source_list_info->Status());
	 else
	    s.appendf("\t%s\n",source_list_info->Status());
      }
      break;
   }
   return s;

final:
   if(ScriptIsOn(stdout))
      tab="# ";
   if(stats.dirs>0)
      s.appendf(plural("%sTotal: %d director$y|ies$, %d file$|s$, %d symlink$|s$\n",
		     stats.dirs,stats.tot_files,stats.tot_symlinks),
	 tab,stats.dirs,stats.tot_files,stats.tot_symlinks);
   if(stats.new_files || stats.new_symlinks)
      s.appendf(plural("%sNew: %d file$|s$, %d symlink$|s$\n",
		     stats.new_files,stats.new_symlinks),
	 tab,stats.new_files,stats.new_symlinks);
   if(stats.mod_files || stats.mod_symlinks)
      s.appendf(plural("%sModified: %d file$|s$, %d symlink$|s$\n",
		     stats.mod_files,stats.mod_symlinks),
	 tab,stats.mod_files,stats.mod_symlinks);
   if(stats.bytes)
      s.appendf("%s%s\n",tab,CopyJob::FormatBytesTimeRate(stats.bytes,transfer_time_elapsed));
   if(stats.del_dirs || stats.del_files || stats.del_symlinks)
      s.appendf(plural(FlagSet(DELETE) ?
	       "%sRemoved: %d director$y|ies$, %d file$|s$, %d symlink$|s$\n"
	      :"%sTo be removed: %d director$y|ies$, %d file$|s$, %d symlink$|s$\n",
	      stats.del_dirs,stats.del_files,stats.del_symlinks),
	 tab,stats.del_dirs,stats.del_files,stats.del_symlinks);
   if(stats.error_count+script_error_count)
      s.appendf(plural("%s%d error$|s$ detected\n",stats.error_count+script_error_count),
	       tab,stats.error_count+script_error_count);
   return s;
}

void  MirrorJob::ShowRunStatus(const SMTaskRef<StatusLine>& s)
{
   int w=s->GetWidthDelayed();
   switch(state)
   {
   case(INITIAL_STATE):
      break;

   // these have a sub-job
   case(WAITING_FOR_TRANSFER):
   case(TARGET_REMOVE_OLD):
   case(TARGET_REMOVE_OLD_FIRST):
   case(TARGET_CHMOD):
   case(TARGET_MKDIR):
   case(SOURCE_REMOVING_SAME):
   case(FINISHING):
   case(DONE):
   case(LAST_EXEC):
      Job::ShowRunStatus(s);
      break;

   case(ASKING_TARGET):
      if(ask_session)
	 s->Show("%s",ask_session->CurrentStatus());
      break;

   case(MAKE_TARGET_DIR):
      s->Show("mkdir `%s' [%s]",printable(target_dir).get(),target_session->CurrentStatus());
      break;

   case(CHANGING_DIR_LINKS):
      s->Show("cd `%s' [%s]",printable(target_dir).get(),link_session->CurrentStatus());
      break;

   case(GETTING_LINK_LIST):
      if(link_list_info)
	 s->Show("%s",link_list_info->Status());
      break;

   case(CHANGING_DIR_SOURCE):
   case(CHANGING_DIR_TARGET):
      if(target_session->IsOpen() && (!source_session->IsOpen() || now%4>=2))
	 s->Show("cd `%s' [%s]",printable(target_dir).get(),target_session->CurrentStatus());
      else if(source_session->IsOpen())
	 s->Show("cd `%s' [%s]",printable(source_dir).get(),source_session->CurrentStatus());
      break;

   case(GETTING_LIST_INFO):
      if(target_list_info && (!source_list_info || now%4>=2))
      {
	 const char *status=target_list_info->Status();
	 int status_w=mbswidth(status, 0);
	 int dw=w-status_w;
	 if(dw<20)
	    dw=20;
	 if(target_relative_dir)
	    s->Show("%s: %s",squeeze_file_name(printable(target_relative_dir),dw),status);
	 else
	    s->Show("%s",status);
      }
      else if(source_list_info)
      {
	 const char *status=source_list_info->Status();
	 int status_w=mbswidth(status, 0);
	 int dw=w-status_w;
	 if(dw<20)
	    dw=20;
	 if(source_relative_dir)
	    s->Show("%s: %s",squeeze_file_name(printable(source_relative_dir),dw),status);
	 else
	    s->Show("%s",status);
      }
      break;
   }
}

xstring& MirrorJob::FormatShortStatus(xstring& s)
{
   if(bytes_to_transfer>0 && (!parent_mirror || parent_mirror->bytes_to_transfer!=bytes_to_transfer)) {
      long long curr_bytes_transferred=GetBytesCount();
      if(parent_mirror)
         curr_bytes_transferred+=bytes_transferred;
      s.appendf("%s/%s (%d%%)",
	 xhuman(curr_bytes_transferred),xhuman(bytes_to_transfer),
	 percent(curr_bytes_transferred,bytes_to_transfer));
      double rate=GetTransferRate();
      if(rate>=1)
	 s.append(' ').append(Speedometer::GetStrProper(rate));
   }
   return s;
}

void MirrorJob::TransferStarted(CopyJob *cp)
{
   if(transfer_count==0)
      root_mirror->transfer_start_ts=now;
   JobStarted(cp);
}
void MirrorJob::JobStarted(Job *j)
{
   AddWaiting(j);
   transfer_count++;
}
void MirrorJob::TransferFinished(Job *j)
{
   long long bytes_count=j->GetBytesCount();
   AddBytesTransferred(bytes_count);
   stats.bytes+=bytes_count;
   stats.time +=j->GetTimeSpent();
   for(int i=0; i<replacing.count(); i++) {
      if(replacing[i]->job!=j)
	 continue;
      // (a source which is kept does not undo what the transfer has replaced)
      if((j->ExitCode()==0 || replacing[i]->job->GetCopy()->SourceKept())
      && replacing[i]->job->GetPut()->ReplacedTarget()) {
	 if(!replaced_links)
	    replaced_links=new FileSet();
	 replaced_links->Add(new FileInfo(replacing[i]->name));
      }
      replacing.remove(i);
      break;
   }
   if(j->ExitCode()==0 && verbose_report>=2) {
      xstring finished;
      const xstring& cmd=j->GetCmdLine();
      if(cmd[0]=='\\')
	 finished.append(cmd+1,cmd.length()-1);
      else
	 finished.append(cmd);
      const xstring& rate=Speedometer::GetStrProper(j->GetTransferRate());
      if(rate.length()>0)
	 finished.append(" (").append(rate).append(')');
      if(!(FlagSet(SCAN_ALL_FIRST) && finished.begins_with("mirror")))
	 Report(_("Finished %s"),finished.get());
   }
   JobFinished(j);
   if(transfer_count==0)
      root_mirror->transfer_time_elapsed += now-root_mirror->transfer_start_ts;
}
void MirrorJob::DirRemoved(const char *name)
{
   if(!removed_dirs)
      removed_dirs=new FileSet();
   removed_dirs->Add(new FileInfo(name));
}
void MirrorJob::JobFinished(Job *j)
{
   if(j->ExitCode()!=0)
      stats.error_count++;
   for(int i=0; i<removing_dirs.count(); i++) {
      if(removing_dirs[i]->job!=j)
	 continue;
      if(j->ExitCode()==0)
	 DirRemoved(removing_dirs[i]->name);
      removing_dirs.remove(i);
      break;
   }
   for(int i=0; i<new_links.count(); i++) {
      if(new_links[i]->job!=j)
	 continue;
      if(j->ExitCode()==0)
	 RemoveSourceLater(new_links[i]->source);
      new_links.remove(i);
      break;
   }
   RemoveWaiting(j);
   Delete(j);
   assert(transfer_count>0);
   transfer_count--;
}

off_t MirrorJob::GetBytesCount()
{
   long long bytes_count=Job::GetBytesCount();
   if(!parent_mirror) {
      // bytes_transferred is cumulative over the mirror tree,
      // add it on the top only
      bytes_count+=bytes_transferred;
   }
   return bytes_count;
}
double MirrorJob::GetTimeSpent()
{
   double t=transfer_time_elapsed;
   if(transfer_count>0)
      t+=now-root_mirror->transfer_start_ts;
   return t;
}

void  MirrorJob::HandleFile(FileInfo *file)
{
   int	 res;
   struct stat st;

   // TODO: get rid of local hacks.

   const char *dst_name=file->name;
   xstring_c flat_name;
   if(FlagSet(TARGET_FLAT))
   {
      flat_name.set(listing_name(basename_ptr(dst_name)));
      dst_name=flat_name;
   }

   // dir_name returns pointer to static data - need to dup it. On the heap:
   // there is no limit on the depth of a directory.
   const xstring_c source_name_buf(dir_file(source_dir,file->name));
   const char *const source_name=source_name_buf;
   const xstring_c target_name_buf(dir_file(target_dir,dst_name));
   const char *target_name=target_name_buf;

   const xstring_c source_name_rel_buf(dir_file(source_relative_dir,file->name));
   const char *const source_name_rel=source_name_rel_buf;
   const xstring_c target_name_rel_buf(dir_file(target_relative_dir,dst_name));
   const char *const target_name_rel=target_name_rel_buf;

   FileInfo::type filetype=FileInfo::NORMAL;
   if(file->Has(file->TYPE))
      filetype=file->filetype;
   else
   {
      FileInfo *target=target_set->FindByName(file->name);
      if(target && target->Has(target->TYPE))
	 filetype=target->filetype;
   }

   switch(filetype)
   {
      case(FileInfo::NORMAL):
      case(FileInfo::REDIRECT):
      {
	 bool remove_target=false;
	 bool cont_this=false;
	 bool use_pget=(pget_n>1) && target_is_local;
	 if(file->Has(file->SIZE) && file->size<pget_minchunk*2)
	    use_pget=false;
	 if(target_is_local)
	 {
	    if(lstat(target_name,&st)!=-1)
	    {
	       // few safety checks.
	       FileInfo *old=new_files_set->FindByName(file->name);
	       if(old)
		  goto skip;  // file has appeared after mirror start
	       old=old_files_set->FindByName(dst_name);
	       if(old && ((old->Has(old->SIZE) && old->size!=st.st_size)
			||(old->Has(old->DATE) && old->date!=st.st_mtime)))
		  goto skip;  // the file has changed after mirror start
	       // chmod would follow a link to what it points at
	       if(!script_only && !S_ISLNK(st.st_mode) && access(target_name,W_OK)==-1)
	       {
		  // try to enable write access.
		  chmod(target_name,st.st_mode|0200);
	       }
	    }
	 }
	 FileInfo *old=target_set->FindByName(FileCopy::TempFileName(dst_name));
	 if(old)
	 {
	    // --flat: what the target has may be another file of this name
	    if(FlagSet(CONTINUE) && !FlagSet(TARGET_FLAT)
	    && old->Has(file->TYPE) && old->filetype==old->NORMAL
	    && (FlagSet(IGNORE_TIME) ||
		(file->Has(file->DATE) && old->Has(old->DATE)
		&& file->date + file->date.ts_prec < old->date - old->date.ts_prec))
	    && file->Has(file->SIZE) && old->Has(old->SIZE)
	    && file->size >= old->size)
	    {
	       cont_this=true;
	       stats.mod_files++;
	    }
	    else if(!to_rm_mismatched->FindByName(dst_name))
	    {
	       if(!FlagSet(OVERWRITE)) {
		  remove_target=true;
		  Report(_("Removing old file `%s'"),target_name_rel);
	       } else {
		  Report(_("Overwriting old file `%s'"),target_name_rel);
	       }
	       stats.mod_files++;
	    }
	    else
	       stats.new_files++;
	 }
	 else if(FlagSet(ONLY_EXISTING))
	 {
	    Report(_("Skipping file `%s' (only-existing)"),source_name_rel);
	    goto skip;
	 }
	 else
	    stats.new_files++;

	 Report(_("Transferring file `%s'"),source_name_rel);
	 const bool remove_source=(remove_source_files && !InMarked(file->name)
	    && !IsFlatTwin(file->name));

	 if(script)
	 {
	    ArgV args(use_pget?"pget":"get");
	    if(use_pget)
	    {
	       args.Append("-n");
	       args.Append(pget_n);
	    }
	    if(cont_this)
	       args.Append("-c");
	    if(remove_target)
	       args.Append("-e");
	    if(FlagSet(ASCII))
	       args.Append("-a");
	    if(remove_source)
	       args.Append("-E");
	    args.Append("-O");
	    args.Append(target_is_local?target_dir.get()
			:target_session->GetConnectURL().get());
	    args.Append(source_session->GetFileURL(file->name));
	    xstring_ca cmd(args.CombineQuoted());
	    ScriptLine(cmd);
	    if(script_only)
	       goto skip;
	 }

	 FileCopyPeer *src_peer=0;
	 if(source_is_local)
	    src_peer=new FileCopyPeerFDStream(new FileStream(source_name,O_RDONLY),FileCopyPeer::GET);
	 else
	    src_peer=new FileCopyPeerFA(source_session->Clone(),file->name,FA::RETRIEVE);

	 FileCopyPeer *dst_peer=0;
	 if(target_is_local)
	    dst_peer=new FileCopyPeerFDStream(new FileStream(target_name,O_WRONLY|O_CREAT|(cont_this?0:O_TRUNC)),FileCopyPeer::PUT);
	 else
	    dst_peer=new FileCopyPeerFA(target_session->Clone(),dst_name,FA::STORE);

	 FileCopy *c=FileCopy::New(src_peer,dst_peer,cont_this);
	 if(remove_source)
	    c->RemoveSourceLater();
	 if(remove_target)
	    c->RemoveTargetFirst();
	 if(FlagSet(ASCII))
	    c->Ascii();
	 const char *copy_name=non_url_name(file->name);
	 CopyJob *cp=(use_pget ? new pgetJob(c,copy_name,pget_n) : new CopyJob(c,copy_name,"mirror"));
	 if(file->Has(file->DATE))
	    cp->SetDate(file->date);
	 if(file->Has(file->SIZE) && !FlagSet(IGNORE_SIZE))
	    cp->SetSize(file->size);
	 // The mode of a link is not changed (MayChangeMode), unless this
	 // transfer puts a file in its place.
	 if(!target_is_local && !FlagSet(NO_PERMS))
	 {
	    const FileInfo *entry=ModeEntry(dst_name);
	    if(entry && entry->TypeIs(entry->SYMLINK))
	       replacing.append(new Replacement(cp,dst_name));
	 }
	 TransferStarted(cp);
	 cp->cmdline.vset("\\transfer `",source_name_rel,"'",NULL);

	 set_state(WAITING_FOR_TRANSFER);
	 break;
      }
      case(FileInfo::DIRECTORY):
      {
	 if(recursion_mode==RECURSION_NEVER || FlagSet(NO_RECURSION))
	    goto skip;

	 bool create_target_subdir=true;
	 const FileInfo *old=0;

	 if(FlagSet(TARGET_FLAT)) {
	    create_target_subdir=false;
	    target_name=target_dir;
	    goto do_submirror;
	 }

	 if(target_set)
	    old=target_set->FindByName(file->name);
	 if(!old)
	 {
	    if(FlagSet(ONLY_EXISTING))
	    {
	       Report(_("Skipping directory `%s' (only-existing)"),target_name_rel);
	       goto skip;
	    }
	 }
	 else if(old->TypeIs(old->DIRECTORY))
	 {
	    create_target_subdir=false;
	 }
	 // before --script is written: the sub-mirror would put a `rm' there
	 if(target_is_local && InMarked(file->name)
	 && (FlagSet(RETR_SYMLINKS)?stat:lstat)(target_name,&st)!=-1 && !S_ISDIR(st.st_mode))
	 {
	    KeepLocalFile(target_name_rel);
	    goto skip;
	 }
	 if(target_is_local && !script_only)
	 {
	    if((FlagSet(RETR_SYMLINKS)?stat:lstat)(target_name,&st)!=-1)
	    {
	       if(S_ISDIR(st.st_mode))
	       {
		  // try to enable write access
		  // only if not enabled as chmod can clear sgid flags on directories
		  if(st.st_mode!=(st.st_mode|0700))
		     chmod(target_name,st.st_mode|0700);
		  create_target_subdir=false;
	       }
	       else
	       {
		  Report(_("Removing old local file `%s'"),target_name_rel);
		  if(remove(target_name)==-1)
		  {
		     eprintf("mirror: remove(%s): %s\n",target_name,strerror(errno));
		     goto skip;
		  }
		  create_target_subdir=true;
	       }
	    }
	 }

      do_submirror:
	 // launch sub-mirror
	 MirrorJob *mj=new MirrorJob(this,
	    source_session->Clone(),target_session->Clone(),
	    source_name,target_name);
	 AddWaiting(mj);
	 mj->cmdline.vset("\\mirror `",source_name_rel,"'",NULL);

	 mj->source_relative_dir.set(source_name_rel);
	 mj->target_relative_dir.set(target_name_rel);

	 mj->create_target_dir=create_target_subdir;
	 mj->marked_listing=marked_listing;
	 const FileInfo *entry=FindTargetEntry(file->name);
	 mj->target_dir_listed=(entry && entry->TypeIs(entry->DIRECTORY));

	 if(verbose_report>=3) {
	    if(FlagSet(SCAN_ALL_FIRST))
	       Report(_("Scanning directory `%s'"),mj->target_relative_dir.get());
	    else
	       Report(_("Mirroring directory `%s'"),mj->target_relative_dir.get());
	 }

	 break;
      }
      case(FileInfo::SYMLINK):
      {
	 if(FlagSet(NO_SYMLINKS))
	    goto skip;

	 if(!file->symlink)
	    goto skip;

	 if(!target_is_local)
	 {
	    if(script)
	    {
	       ArgV args("ln");
	       args.Append("-s");
	       args.Append(file->symlink);
	       args.Append(target_name);
	       xstring_ca cmd(args.CombineQuoted());
	       ScriptLine(cmd);
	       if(script_only)
		  goto skip;
	    }
	    bool remove_target=false;
	    FileInfo *old=target_set->FindByName(dst_name);
	    if(old && !to_rm_mismatched->FindByName(dst_name))
	    {
	       Report(_("Removing old file `%s'"),target_name_rel);
	       remove_target=true;
	       stats.mod_symlinks++;
	    }
	    else
	       stats.new_symlinks++;
	    Report(_("Making symbolic link `%s' to `%s'"),target_name_rel,file->symlink.get());
	    mvJob *j=new mvJob(target_session->Clone(),file->symlink,target_name,FA::SYMLINK);
	    if(remove_target)
	       j->RemoveTargetFirst();
	    JobStarted(j);
	    if(remove_source_files)
	       new_links.append(new NewLink(j,file));
	    break;
	 }

	 // (a directory too: remove() takes an empty one)
	 struct stat st;
	 if(InMarked(file->name) && lstat(target_name,&st)!=-1)
	 {
	    KeepLocalFile(target_name_rel);
	    goto skip;
	 }

	 if(script)
	 {
	    ArgV args("shell");
	    args.Append("ln");
	    args.Append("-sf");
	    args.Append(shell_encode(file->symlink));
	    args.Append(shell_encode(target_name));
	    xstring_ca cmd(args.CombineQuoted());
	    ScriptLine(cmd);
	    if(script_only)
	       goto skip;
	 }

	 if(lstat(target_name,&st)!=-1)
	 {
	    Report(_("Removing old local file `%s'"),target_name_rel);
	    stats.mod_symlinks++;
	    if(remove(target_name)==-1)
	    {
	       eprintf("mirror: remove(%s): %s\n",target_name,strerror(errno));
	       goto skip;
	    }
	 }
	 else
	 {
	    if(FlagSet(ONLY_EXISTING))
	    {
	       Report(_("Skipping symlink `%s' (only-existing)"),target_name_rel);
	       goto skip;
	    }
	    stats.new_symlinks++;
	 }
	 Report(_("Making symbolic link `%s' to `%s'"),target_name_rel,file->symlink.get());
	 res=symlink(file->symlink,target_name);
	 if(res==-1)
	 {
	    eprintf("mirror: symlink(%s): %s\n",target_name,strerror(errno));
	    if(remove_source_files)
	       stats.error_count++;    // the source keeps it, and --loop ends
	 }
	 else
	    RemoveSourceLater(file);
	 break;
      }
   case FileInfo::UNKNOWN:
      break;
   }
skip:
   return;
}

// --skip-noaccess. What is left out here is not missing: with --flat the names
// in a directory are not known.
void MirrorJob::ExcludeUnaccessible()
{
   const int count=to_transfer->count();
   int dirs=0,dirs_left=0;
   to_transfer->Count(&dirs,NULL,NULL,NULL);
   to_transfer->ExcludeUnaccessible(source_session->GetUser());
   if(to_transfer->count()==count)
      return;
   to_transfer->Count(&dirs_left,NULL,NULL,NULL);
   if(dirs_left==dirs)
      return;
   unreadable_dirs=true;
   if(FlagSet(TARGET_FLAT))
      root_mirror->flat_unknown=true;
}

// --no-empty-dirs: nothing here is to be transferred. Whether the source has
// something nevertheless, which was skipped, or left out by a pattern, a date,
// a size or its mode.
bool MirrorJob::SomethingLeftOut() const
{
   if(skipped_below || unreadable_dirs)
      return true;
   if(source_set_excluded && source_set_excluded->count()>0 && !FlagSet(DELETE_EXCLUDED))
      return true;
   int dirs=0;
   source_set->Count(&dirs,NULL,NULL,NULL);
   return dirs<source_set->count();
}

// --flat --loop: of several source files with one base name the same one is
// taken in every round. They would replace each other, and the loop never end.
// `there' has the source files which the target has, with --Remove-source-files.
void MirrorJob::ChooseFlat(const FileSet *there)
{
   to_transfer->rewind();
   for(FileInfo *file=to_transfer->curr(); file; file=to_transfer->next())
   {
      const xstring& base=xstring::get_tmp(basename_ptr(file->name));
      const xstring *chosen=flat_chosen.lookup(base);
      if(!chosen)
      {
	 flat_chosen.add(base,new xstring(file->name.get()));
	 continue;
      }
      if(chosen->eq(file->name))
	 continue;
      if(remove_source_files)
	 AddFlatTwin(file);	// said with the files which stay
      else
	 eprintf("mirror: %s: %s\n",printable(file->name).get(),
	    _("not transferred, with --flat another file has this name"));
      to_transfer->SubtractCurr();
   }
   // What the target has is the chosen file: another one of its name is not
   // there, whatever it looks like, and stays in the source.
   if(!same)
      return;
   same->rewind();
   for(FileInfo *file=same->curr(); file; file=same->next())
   {
      const xstring& base=xstring::get_tmp(basename_ptr(file->name));
      const xstring *chosen=flat_chosen.lookup(base);
      if(!chosen)	// it may be removed: another one must not replace it
	 flat_chosen.add(base,new xstring(file->name.get()));
      else if(!chosen->eq(file->name))
	 same->SubtractCurr();
   }
   for(int i=0; there && i<there->count(); i++)
   {
      const FileInfo *file=(*there)[i];
      const xstring *chosen=flat_chosen.lookup(xstring::get_tmp(basename_ptr(file->name)));
      if(chosen && !chosen->eq(file->name))
	 AddFlatTwin(file);
   }
}

void MirrorJob::AddFlatTwin(const FileInfo *file)
{
   if(!flat_twins)
      flat_twins=new FileSet();
   flat_twins->Add(new FileInfo(*file));
}

// Notes the files of `set' whose base name more than one file of `among' has.
void MirrorJob::NoteFlatTwins(const FileSet *among,const FileSet *set)
{
   if(!set)
      return;
   xmap<int> count;
   for(int i=0; i<among->count(); i++)
   {
      const FileInfo *file=(*among)[i];
      if(!file->TypeIs(file->DIRECTORY))
	 count[xstring::get_tmp(listing_name(basename_ptr(file->name)))]++;
   }
   for(int i=0; i<set->count(); i++)
   {
      const FileInfo *file=(*set)[i];
      if(file->TypeIs(file->DIRECTORY)
      || count[xstring::get_tmp(listing_name(basename_ptr(file->name)))]<2)
	 continue;
      AddFlatTwin(file);
   }
}

// --Remove-source-files: what the target holds under the name of several source
// files is not known, so each of them stays. With --flat a file which was not
// sent stays too, unless the target has a file of its size under its name: only
// names may have been compared, and the file there be an excluded one.
void MirrorJob::KeepFlatSources()
{
   if(flat_twins)
   {
      remove_this_source_dir=false;
      // with --loop they are said once, after the last round
      if(!FlagSet(LOOP))
	 ReportFlatTwins();
      if(same)
	 same->SubtractAny(flat_twins.get());
   }
   if(!FlagSet(TARGET_FLAT) || parent_mirror || !same)
      return;
   same->rewind();
   for(const FileInfo *file=same->curr(); file; file=same->next())
   {
      if(file->TypeIs(file->DIRECTORY))
	 continue;
      const FileInfo *old=target_set?target_set->FindByName(listing_name(basename_ptr(file->name))):0;
      const char *why=0;
      if(flat_unknown)
	 why=_("source file not removed, with --flat not every name of the source is known");
      else if(!(old && file->Has(file->SYMLINK_DEF) && old->Has(old->SYMLINK_DEF))  // links were compared
      && !(old && file->Has(file->SIZE) && old->Has(old->SIZE) && file->size==old->size))
	 why=_("source file not removed, with --flat the target's file is not known to have its size");
      if(!why)
	 continue;
      eprintf("mirror: %s: %s\n",printable(file->name).get(),why);
      stats.error_count++;
      same->SubtractCurr();
      remove_this_source_dir=false;
   }
}

// One line and one error for each source file which stays for its twins.
void MirrorJob::ReportFlatTwins()
{
   for(int i=0; flat_twins && i<flat_twins->count(); i++)
   {
      eprintf("mirror: %s: %s\n",printable((*flat_twins)[i]->name).get(),
	 _("source file not removed, with --flat another file has this name"));
      stats.error_count++;
   }
}

void  MirrorJob::InitSets()
{
   if(FlagSet(TARGET_FLAT) && !parent_mirror && target_set)
      source_set->Sort(FileSet::BYNAME_FLAT);

   source_set->Count(NULL,&stats.tot_files,&stats.tot_symlinks,&stats.tot_files);

   to_rm=new FileSet(target_set);
   to_rm->SubtractAny(source_set);

   if(FlagSet(DELETE_EXCLUDED) && target_set_excluded)
      to_rm->Merge(target_set_excluded);

   to_transfer=new FileSet(source_set);

   // --flat --Remove-source-files: the source files which the target has, by
   // their whole paths. `same' is made by base names, where a file which is
   // sent takes every one of its name out of it.
   Ref<FileSet> there;

   if(!FlagSet(TRANSFER_ALL)) {
      same=new FileSet(source_set);

      int ignore=0;
      if(FlagSet(ONLY_NEWER))
	 ignore|=FileInfo::IGNORE_SIZE_IF_OLDER|FileInfo::IGNORE_DATE_IF_OLDER;
      if(!FlagSet(UPLOAD_OLDER) && strcmp(target_session->GetProto(),"file"))
	 ignore|=FileInfo::IGNORE_DATE_IF_OLDER;
      if(FlagSet(IGNORE_TIME))
	 ignore|=FileInfo::DATE;
      if(FlagSet(IGNORE_SIZE))
	 ignore|=FileInfo::SIZE;
      to_transfer->SubtractSame(target_set,ignore);

      same->SubtractAny(to_transfer);

      if(FlagSet(TARGET_FLAT) && !parent_mirror && target_set && remove_source_files)
      {
	 there=new FileSet(source_set);
	 there->rewind();
	 for(const FileInfo *file=there->curr(); file; file=there->next())
	 {
	    const FileInfo *old=target_set->FindByName(file->name);
	    if(!old || !file->SameAs(old,ignore))
	       there->SubtractCurr();
	 }
      }
   }

   if(newer_than!=NO_DATE)
      to_transfer->SubtractNotNewerThan(newer_than);
   if(older_than!=NO_DATE)
      to_transfer->SubtractNotOlderThan(older_than);
   if(size_range)
      to_transfer->SubtractSizeOutside(size_range);

   if(FlagSet(SCAN_ALL_FIRST)) {
      to_mkdir=new FileSet(to_transfer);
      to_mkdir->SubtractNotDirs();
      to_mkdir->SubtractAny(target_set);
   }

   switch(recursion_mode) {
   case RECURSION_NEVER:
      to_transfer->SubtractDirs();
      break;
   case RECURSION_MISSING:
      to_transfer->SubtractDirs(target_set);
      break;
   case RECURSION_NEWER:
      to_transfer->SubtractNotOlderDirs(target_set);
      break;
   case RECURSION_ALWAYS:
      break;
   }

   if(skip_noaccess)
      ExcludeUnaccessible();

   new_files_set=new FileSet(to_transfer);
   new_files_set->SubtractAny(target_set);
   old_files_set=new FileSet(target_set);
   old_files_set->SubtractNotIn(to_transfer);

   to_rm_mismatched=new FileSet(old_files_set);
   to_rm_mismatched->SubtractSameType(to_transfer);
   to_rm_mismatched->SubtractNotDirs();

   if(!FlagSet(DELETE))
      to_transfer->SubtractAny(to_rm_mismatched);
   // no directory is removed for a name which the server reads another way
   to_rm_mismatched->SubtractAny(renamed);

   // what is replaced by another kind of thing is removed first
   SubtractMarked(to_rm_mismatched.get_non_const(),to_transfer.get_non_const());
   SubtractMarked(to_rm.get_non_const());
   if(FlagSet(TARGET_FLAT) && flat_marked)
   {
      to_rm->Empty();
      to_rm_mismatched->Empty();
   }

   if(FlagSet(TARGET_FLAT) && !parent_mirror && target_set) {
      source_set->Unsort();
      to_transfer->UnsortFlat();
      to_transfer->SubtractDirs();
      if(same)	   // not with --transfer-all
	 same->UnsortFlat();
      to_mkdir->Empty();
      new_files_set->UnsortFlat();
      if(there)
	 there->UnsortFlat();
      KeepSkippedFlat();
      remove_base_names(there.get_non_const(),flat_kept.get());
      if(FlagSet(LOOP))
	 ChooseFlat(there.get());
      if(remove_source_files)
      {
	 // of those which are sent, and of those which the target has already
	 NoteFlatTwins(to_transfer.get(),to_transfer.get());
	 NoteFlatTwins(source_set.get(),there.get());
      }
   }
   // Modes, and source files to remove. Here `same' has the whole paths with
   // --flat too, which tell the directory of a file.
   SubtractMarked(same.get_non_const());

   const char *sort_by=ResMgr::Query("mirror:sort-by",0);
   bool desc=strstr(sort_by,"-desc");
   if(!strncmp(sort_by,"name",4))
      to_transfer->SortByPatternList(ResMgr::Query("mirror:order",0));
   else if(!strncmp(sort_by,"date",4))
      to_transfer->Sort(FileSet::BYDATE);
   else if(!strncmp(sort_by,"size",4))
      to_transfer->Sort(FileSet::BYSIZE,false,true);
   if(desc)
      to_transfer->ReverseSort();

   int dir_count=0;
   if(to_mkdir) {
      to_mkdir->Count(&dir_count,NULL,NULL,NULL);
      only_dirs = (dir_count==to_mkdir->count());
   } else {
      to_transfer->Count(&dir_count,NULL,NULL,NULL);
      only_dirs = (dir_count==to_transfer->count());
      // With --only-existing the target is listed by now: a directory whose
      // files are up to date is not an empty one.
      int same_dirs=0;
      if(same)
	 same->Count(&same_dirs,NULL,NULL,NULL);
      if(target_set && same && same_dirs<same->count())
	 only_dirs=false;
   }
}

bool MirrorJob::SkipsLinkedDirs() const
{
   // --flat and --recursion=never enter no directory of the target.
   return FlagSet(DELETE) && !FlagSet(TARGET_FLAT) && recursion_mode!=RECURSION_NEVER;
}

// The listing of the target shows what is a link in it. Another look is needed
// where the target is listed only after its directories have been entered
// (--depth-first), and where that listing does not show all links: -L follows
// them. SFTP is always asked as well. The listing of an HTTP server never shows
// one; that of a proxy for FTP (hftp) can.
bool MirrorJob::NeedLinkList() const
{
   if(target_is_local)
      return false;
   const char *proto=target_session->GetProto();
   if(!strcmp(proto,"http") || !strcmp(proto,"https"))
      return false;
   // --flat --depth-first transfers into the target before it is listed: a
   // mode must not be changed through a link of it.
   if(FlagSet(TARGET_FLAT) && FlagSet(DEPTH_FIRST) && !parent_mirror && !FlagSet(NO_PERMS))
      return true;
   if(!SkipsLinkedDirs())
      return false;
   if(FlagSet(RETR_SYMLINKS) || !strcmp(proto,"sftp"))
      return true;
   return !target_set
      && (create_target_dir || (FlagSet(DEPTH_FIRST) && !FlagSet(ONLY_EXISTING)));
}

const FileInfo *MirrorJob::FindTargetEntry(const char *name) const
{
   const FileInfo *f=0;
   if(target_links)
      f=target_links->FindByName(name);
   // A look for links has one directory. With --scan-all-first the root mirror
   // also has the entries below it, by the whole path.
   if(!f && target_links_below)
      f=target_links_below->FindByName(name);
   if(!f && target_set)
      f=target_set->FindByName(name);
   if(!f && target_set_excluded)
      f=target_set_excluded->FindByName(name);
   return f;
}

// Why the directory `name' of the target must not be entered, or null.
const char *MirrorJob::LinkedTarget(const char *name) const
{
   if(target_is_local)
   {
      // Without -L mirror replaces a link by a directory before anything below
      // it. --script replaces nothing, and with --scan-all-first its script has
      // no command which would.
      if(!FlagSet(RETR_SYMLINKS) && !(script_only && FlagSet(SCAN_ALL_FIRST)))
	 return 0;
      const char *path=dir_file(target_dir,name);
      struct stat st;
      if(lstat(path,&st)==-1 || !S_ISLNK(st.st_mode)
      || stat(path,&st)==-1 || !S_ISDIR(st.st_mode))
	 return 0;
   }
   else
   {
      const FileInfo *f=FindTargetEntry(name);
      if(!f)
	 return 0;
      // it may be a link
      if(!f->Has(f->TYPE) || f->filetype==f->UNKNOWN)
	 return _("directory skipped, the type of the target is unknown");
      if(f->filetype!=f->SYMLINK)
	 return 0;
   }
   return _("directory skipped, the target is a symbolic link");
}

// A listing which may be forged, or may name an entry otherwise than it is
// called, is not acted on, on either side, with -e or --Remove-source-files: see
// FileInfo::Doubtful().
bool MirrorJob::GuardsSource() const
{
   return !source_is_local && (FlagSet(DELETE) || remove_source_files);
}

// Also where modes are changed: the listing tells which entries are links.
bool MirrorJob::GuardsTarget() const
{
   return !target_is_local && (FlagSet(DELETE) || remove_source_files || !FlagSet(NO_PERMS));
}

// Whether the server is asked before this side of a sub-mirror is listed, so
// that a directory which is changed is not a symbolic link (FISH).
bool MirrorJob::AsksAboutLinks(const FileAccessRef& session) const
{
   if(!parent_mirror)	// the user has named it: it may be a link
      return false;
   // -L follows the links of the source.
   if(&session==&source_session)
      return GuardsSource() && !FlagSet(RETR_SYMLINKS);
   return !target_is_local && SkipsLinkedDirs();
}

void MirrorJob::DontAskAboutLinks()
{
   // pooled sessions keep the flag
   if(source_session)
      source_session->RefuseLinks(false);
   if(target_session)
      target_session->RefuseLinks(false);
   if(link_session)
      link_session->RefuseLinks(false);
}

// Something here is left as it is: the directories above are not empty.
void MirrorJob::SomethingSkipped()
{
   for(MirrorJob *mj=this; mj; mj=mj->parent_mirror)
   {
      mj->remove_this_source_dir=false;
      mj->skipped_below=true;
   }
}

// The entry is taken out of every set (SkipEntries), so that nothing is done
// with it on either side. Without `why' it is not an error.
void MirrorJob::LeaveAlone(const char *name,const char *rel_dir,const char *why)
{
   if(left_alone && left_alone->FindByName(name))
      return;
   if(why)
   {
      eprintf("mirror: %s: %s\n",printable(dir_file(rel_dir,name)).get(),why);
      stats.error_count++;
   }
   if(!left_alone)
      left_alone=new FileSet();
   left_alone->Add(new FileInfo(name));
   SomethingSkipped();
}

// The server did not list the directory of this sub-mirror as one: nothing is
// done in it, and the mirror above does not change its mode.
void MirrorJob::SkipThisDir(const char *rel_dir)
{
   eprintf("mirror: %s: %s\n",printable(rel_dir).get(),
      _("directory skipped, it is a symbolic link or the server did not list it"));
   stats.error_count++;
   SomethingSkipped();
   if(FlagSet(TARGET_FLAT))
      root_mirror->flat_unknown=true;
   // --scan-all-first changes modes in the root mirror, by the whole path.
   MirrorJob *up=(FlagSet(SCAN_ALL_FIRST)?root_mirror:parent_mirror);
   if(!up->kept_modes)
      up->kept_modes=new FileSet();
   up->kept_modes->Add(new FileInfo(FlagSet(SCAN_ALL_FIRST)?target_relative_dir.get()
      :basename_ptr(target_relative_dir)));
}

// Skips the entries of `set' which are in doubt; when `only' is given, those
// which it names.
void MirrorJob::SkipDoubtfulIn(const Ref<FileSet>& set,const FileAccessRef& session,
   const char *rel_dir,const FileSet *only)
{
   if(!set)
      return;
   const bool text=FileSet::FromTextLines(session->GetProto());
   const bool flat=FlagSet(TARGET_FLAT);
   const bool excluded=(&set==&source_set_excluded);
   for(int i=0; i<set->count(); i++)
   {
      const FileInfo *file=(*set)[i];
      if(!file->ambiguous && !(text && file->Doubtful()))
	 continue;
      if(flat && excluded)
      {
	 // The target is listed by the root mirror, later. An entry of two
	 // kinds may be a directory which the patterns would let through.
	 if(file->ambiguous)
	    root_mirror->flat_unknown=true;
	 if(!root_mirror->flat_excluded)
	    root_mirror->flat_excluded=new FileSet();
	 FileInfo *kept=new FileInfo(listing_name(basename_ptr(file->name)));
	 kept->longname.set(dir_file(rel_dir,file->name));
	 root_mirror->flat_excluded->Add(kept);
	 continue;
      }
      if(only && !only->FindByName(file->name))
	 continue;
      const char *why=_("skipped, the listing leaves what it is in doubt");
      // A directory of the flat target has nothing to do with the source
      // directory of its name, which must not be left out with it.
      if(flat && &session==&target_session)
      {
	 if(!root_mirror->flat_kept || !root_mirror->flat_kept->FindByName(file->name))
	 {
	    eprintf("mirror: %s: %s\n",printable(dir_file(rel_dir,file->name)).get(),why);
	    stats.error_count++;
	    SomethingSkipped();
	 }
      }
      else
      {
	 // what may be a directory has names which are not known now
	 if(flat && (file->ambiguous
	 || !(file->TypeIs(file->NORMAL) || file->TypeIs(file->SYMLINK))))
	    root_mirror->flat_unknown=true;
	 LeaveAlone(file->name,rel_dir,why);
      }
      if(flat)
      {
	 if(!root_mirror->flat_kept)
	    root_mirror->flat_kept=new FileSet();
	 root_mirror->flat_kept->Add(new FileInfo(listing_name(basename_ptr(file->name))));
      }
   }
}

void MirrorJob::SkipDoubtful()
{
   if(FlagSet(DELETE) || remove_source_files)
      SkipDoubtfulIn(source_set,source_session,source_relative_dir);
   // What the patterns leave out of the source is not missing on the target,
   // where the listing may be wrong about it: see what the target has.
   if(FlagSet(DELETE) && (target_set || FlagSet(TARGET_FLAT)))
      SkipDoubtfulIn(source_set_excluded,source_session,source_relative_dir,target_set.get());
   else if(FlagSet(DELETE) && FlagSet(NO_EMPTY_DIRS) && source_set_excluded)
   {
      // The target is not listed yet. This directory is not empty (it would
      // be removed there): the look above follows when the target is known.
      const bool text=FileSet::FromTextLines(source_session->GetProto());
      for(int i=0; i<source_set_excluded->count(); i++)
      {
	 const FileInfo *file=(*source_set_excluded)[i];
	 if(file->ambiguous || (text && file->Doubtful()))
	 {
	    SomethingSkipped();
	    break;
	 }
      }
   }
   // A file which the target seems to have already is removed from the source.
   if(target_is_local || !(FlagSet(DELETE) || remove_source_files))
      return;
   SkipDoubtfulIn(target_set,target_session,target_relative_dir);
   // the excluded entries of the target are left alone anyway, mostly
   SkipDoubtfulIn(target_set_excluded,target_session,target_relative_dir,
      FlagSet(DELETE) && FlagSet(DELETE_EXCLUDED)?0:source_set.get());
   // the look before the target is listed: only what is entered matters
   if(source_set)
      SkipDoubtfulIn(target_links,target_session,target_relative_dir,source_set.get());

   // An FTP or FISH listing can show a link under another name: `a -> b' is
   // read as `a', and a leading space can be lost. A directory of the source
   // with such a name, which the target does not show, may be there as a link.
   if(!source_set || !SkipsLinkedDirs() || !FileSet::FromTextLines(target_session->GetProto()))
      return;
   for(int i=0; i<source_set->count(); i++)
   {
      const FileInfo *file=(*source_set)[i];
      const char *base=basename_ptr(file->name);
      if(file->TypeIs(file->DIRECTORY) && (base[0]==' ' || strstr(base," -> "))
      && !FindTargetEntry(file->name))
	 LeaveAlone(file->name,source_relative_dir,_("skipped, the listing leaves what it is in doubt"));
   }
}

// With -e nothing is uploaded, deleted or changed through a link on the target:
// what is behind it is not part of the target tree. The source keeps its files.
void MirrorJob::SkipLinkedDirs()
{
   if(!SkipsLinkedDirs() || !source_set)
      return;
   source_set->rewind();
   for(FileInfo *file=source_set->curr(); file; file=source_set->next())
   {
      const FileInfo *old=target_set?target_set->FindByName(file->name):0;
      // --recursion=missing does not enter it anyway (InitSets)
      const bool missing_only=(recursion_mode==RECURSION_MISSING
	 && file->TypeIs(file->DIRECTORY) && old && old->TypeIs(old->DIRECTORY));
      if(!file->Has(file->TYPE))
      {
	 // HandleFile takes it for what the target has under its name
	 if(!old && target_set_excluded)
	    old=target_set_excluded->FindByName(file->name);
	 if(!old || !old->TypeIs(old->DIRECTORY))
	    continue;
      }
      else if(file->filetype!=file->DIRECTORY)
	 continue;
      if(left_alone && left_alone->FindByName(file->name))
	 continue;
      const char *why=LinkedTarget(file->name);
      if(why)
	 LeaveAlone(file->name,target_relative_dir,missing_only?0:why);
   }
}

// A file sent as `1~2' may be listed by the target as `1-2'. Notes how it lists
// each entry of the source: at once, from all that the source has, as patterns,
// skipped entries and --depth-first leave less of it later. With --flat the root
// mirror needs the names of all directories.
void MirrorJob::NoteListedNames()
{
   if(target_is_local)
      return;
   const bool flat=FlagSet(TARGET_FLAT);
   MirrorJob *mj=(flat?root_mirror:this);
   xstring buf;
   for(int n=0; n<2; n++)
   {
      const FileSet *set=(n?source_set_excluded:source_set).get();
      for(int i=0; set && i<set->count(); i++)
      {
	 const FileInfo *file=(*set)[i];
	 if(flat && file->TypeIs(file->DIRECTORY))
	    continue;   // the target has none of the source's directories
	 const char *base=basename_ptr(file->name);
	 const char *listed=target_session->ListedName(base,buf);
	 if(listed==base)
	    continue;
	 FileInfo *fi=new FileInfo(flat?dir_file(source_relative_dir,file->name):file->name.get());
	 fi->SetLongName(listing_name(listed));
	 fi->SetRank(n);
	 if(!mj->listed_names)
	    mj->listed_names=new FileSet();
	 mj->listed_names->Add(fi);
      }
   }
}

static FileInfo *take_by_name(FileSet *set,const char *name)
{
   const FileInfo *old=(set?set->FindByName(name):0);
   if(!old)
      return 0;
   FileInfo *fi=new FileInfo(*old);
   set->SubtractByName(name);
   return fi;
}

// Gives the entries of the target the names of the source, before anything
// compares them, so that all sets have one name for one file. Two source entries
// which the server lists under one name would replace each other: only one is
// acted on, the one listed by its own name if there is such. When that one is
// excluded, what the target has may be the file of the skipped one: it stays.
void MirrorJob::MatchListedNames()
{
   if(!listed_names)
      return;
   const bool flat=FlagSet(TARGET_FLAT);
   FileSet taken;	// by the listed name; `longname' is the source's, rank 1: excluded
   FileSet lost;	// the listed names of what is skipped here
   for(int others=0; others<2; others++)
   {
      for(int i=0; i<listed_names->count(); i++)
      {
	 const FileInfo *file=(*listed_names)[i];
	 xstring name;
	 name.set(flat?listing_name(basename_ptr(file->name)):file->name.get());
	 if(name.eq(file->longname)==(others!=0))
	    continue;
	 FileInfo *twin=taken.FindByName(file->longname);
	 if(!twin)
	 {
	    FileInfo *fi=new FileInfo(file->longname);
	    fi->SetLongName(name);
	    fi->SetRank(file->GetRank());
	    taken.Add(fi);
	 }
	 else if(file->GetRank())
	    continue;
	 else if(twin->longname.eq(name))
	    twin->SetRank(0);	// --flat: this file of the same name is sent
	 else
	 {
	    LeaveAlone(file->name,flat?0:source_relative_dir.get(),
	       _("skipped, the server lists another entry under the same name"));
	    lost.Add(new FileInfo(file->longname));
	 }
      }
   }

   FileSet entries;
   for(int i=0; i<taken.count(); i++)
   {
      const char *listed=taken[i]->name;
      const char *name=taken[i]->longname;
      if(taken[i]->GetRank() && lost.FindByName(listed))
      {
	 // the target's entry has this name below
	 if(!flat)
	    LeaveAlone(name,0,0);
	 else if(target_set)	// else directories follow, which may send this name
	 {
	    if(!flat_kept)
	       flat_kept=new FileSet();
	    flat_kept->Add(new FileInfo(name));
	 }
      }
      if(!strcmp(listed,name))
	 continue;
      FileInfo *fi=take_by_name(target_links.get_non_const(),listed);
      if(fi)
      {
	 fi->SetName(name);
	 target_links->Add(fi);
      }
      fi=take_by_name(target_set.get_non_const(),listed);
      if(!fi)
	 fi=take_by_name(target_set_excluded.get_non_const(),listed);
      if(!fi)
	 continue;
      fi->SetName(name);
      entries.Add(fi);
      if(!renamed)
	 renamed=new FileSet();
      renamed->Add(new FileInfo(name));
   }
   if(!entries.count())
      return;
   // the listing was filtered by the other name
   if(!target_set_excluded)
      target_set_excluded=new FileSet();
   entries.Exclude(target_relative_dir,top_exclude?top_exclude.get():exclude,
      target_set_excluded.get_non_const());
   target_set->Merge(&entries);
}

// The entries which are not acted on are taken out of every set, so that they
// stay on both sides: a skipped one never counts as missing on the source.
void MirrorJob::SkipEntries()
{
   SkipDoubtful();
   SkipLinkedDirs();
   if(!left_alone)
      return;
   remove_trees(source_set.get_non_const(),left_alone.get());
   remove_trees(target_set.get_non_const(),left_alone.get());
   remove_trees(target_set_excluded.get_non_const(),left_alone.get());
}

// With --flat, after the root mirror has the sets of all directories.
void MirrorJob::KeepSkippedFlat()
{
   // An honest file which shares its name with a skipped entry is not fetched.
   to_transfer->rewind();
   for(FileInfo *file=to_transfer->curr(); file && flat_kept; file=to_transfer->next())
   {
      if(!flat_kept->FindByName(listing_name(basename_ptr(file->name))))
	 continue;
      eprintf("mirror: %s: %s\n",printable(file->name).get(),
	 _("not transferred, with --flat another entry of this name is skipped"));
      to_transfer->SubtractCurr();
   }
   remove_base_names(same.get_non_const(),flat_kept.get());
   remove_base_names(to_rm_mismatched.get_non_const(),flat_kept.get());
   if(!FlagSet(DELETE))
      return;
   remove_base_names(to_rm.get_non_const(),flat_kept.get());
   to_rm->rewind();
   for(FileInfo *file=to_rm->curr(); file && flat_excluded; file=to_rm->next())
   {
      const FileInfo *kept=flat_excluded->FindByName(listing_name(basename_ptr(file->name)));
      if(!kept)
	 continue;
      eprintf("mirror: %s: %s\n",printable(kept->longname).get(),
	 _("skipped, the listing leaves what it is in doubt"));
      stats.error_count++;
      to_rm->SubtractCurr();
   }
   if(flat_unknown && to_rm->count()>0)
   {
      eprintf("mirror: %s\n",
	 _("nothing is removed: with --flat not every name of the source is known"));
      stats.error_count++;
      to_rm->Empty();
   }
}

// See marked_listing. One line says so, at the first such directory on the way
// down; it is an error when something was asked to be removed.
void MirrorJob::NoteRejectedLines(const FileSet *set,const char *rel_dir)
{
   if(!set || !set->HasRejectedLines())
      return;
   const bool removes=(FlagSet(DELETE) || remove_source_files || remove_source_dirs);
   if(!marked_listing && (removes || !FlagSet(NO_PERMS)))
   {
      eprintf("mirror: %s: %s\n",printable(rel_dir?rel_dir:".").get(),
	 _("the listing has lines which were not understood, nothing is removed and no mode is changed there"));
      if(removes)
	 stats.error_count++;
   }
   marked_listing=true;
   SomethingSkipped();	   // nothing above counts as empty, nor is a source directory removed
   if(FlagSet(TARGET_FLAT))
      root_mirror->flat_marked=true;
   // --scan-all-first removes and changes modes in the root mirror, by the whole path.
   if(FlagSet(SCAN_ALL_FIRST) && parent_mirror)
   {
      if(!root_mirror->marked_dirs)
	 root_mirror->marked_dirs=new FileSet();
      root_mirror->marked_dirs->Add(new FileInfo(source_relative_dir));
   }
}

// Whether the entry `name' of this mirror is in a marked directory.
bool MirrorJob::InMarked(const char *name) const
{
   if(marked_listing)
      return true;
   if(!marked_dirs)
      return false;
   for(const char *slash=strchr(name,'/'); slash; slash=strchr(slash+1,'/'))
   {
      xstring dir;
      dir.nset(name,slash-name);
      if(marked_dirs->FindByName(dir))
	 return true;
   }
   return false;
}

void MirrorJob::KeepLocalFile(const char *rel_name)
{
   eprintf("mirror: %s: %s\n",printable(rel_name).get(),
      _("skipped, a listing with lines which were not understood does not replace a local file"));
   stats.error_count++;
}

// Takes the entries in a marked directory out of `set', and their names out of `also'.
void MirrorJob::SubtractMarked(FileSet *set,FileSet *also) const
{
   if(!set)
      return;
   set->rewind();
   for(const FileInfo *file=set->curr(); file; file=set->next())
   {
      if(!InMarked(file->name))
	 continue;
      if(also)
	 also->SubtractByName(file->name);
      set->SubtractCurr();
   }
}

// What the listing of the target says about the entry whose mode is changed.
// With --flat the files are in the top directory of the target, which the root
// mirror lists.
const FileInfo *MirrorJob::ModeEntry(const char *name) const
{
   if(FlagSet(TARGET_FLAT))
      return root_mirror->FindTargetEntry(name);
   return FindTargetEntry(name);
}

// The name under which the target is asked about a file of `same'. With --flat
// all files are in its top directory. With fish:charset it is the name which the
// target lists: the answer of FISH is matched with the name asked for. "./" keeps
// a name from being read as a home directory, or as an option of the command
// which a FISH server runs.
const char *MirrorJob::AskName(const FileInfo *file) const
{
   const char *name=file->name;
   const char *base=basename_ptr(name);
   xstring dir,buf;
   dir.nset(name,FlagSet(TARGET_FLAT)?0:base-name);
   const char *listed=target_session->ListedName(base,buf);
   if(!dir.length() && (base[0]=='~' || base[0]=='-' || listed[0]=='~' || listed[0]=='-'))
      dir.set("./");
   return xstring::cat(dir.get(),listed,NULL);
}

// Asks the target about the files in `same', which this run has not transferred,
// in one batch and past the listing and the cache. False for a local and an SFTP
// target, which tell of their entries one by one.
bool MirrorJob::AskTarget()
{
   // `same' is null with --transfer-all
   if(!same || target_is_local || !strcmp(target_session->GetProto(),"sftp"))
      return false;
   asked=new FileSet();
   same->rewind();
   for(const FileInfo *file=same->curr(); file; file=same->next())
   {
      if(file->TypeIs(file->DIRECTORY) || file->TypeIs(file->SYMLINK))
	 continue;
      FileInfo *fi=new FileInfo(AskName(file));
      fi->Need(fi->SIZE);
      asked->Add(fi);
   }
   if(asked->count()>0)
   {
      ask_session=target_session->Clone();
      ask_session->GetInfoArray(asked.get_non_const());
   }
   return true;
}

// Takes out of `same' what the target has not confirmed: the source keeps it.
void MirrorJob::KeepUnconfirmed()
{
   // by the user's will the sizes may differ: then the file has to be there.
   // Not with --flat, where it may be another file of the name.
   const bool any_size=FlagSet(ASCII|IGNORE_SIZE|ONLY_NEWER) && !FlagSet(TARGET_FLAT);
   same->rewind();
   for(const FileInfo *file=same->curr(); file; file=same->next())
   {
      if(file->TypeIs(file->DIRECTORY))
	 continue;
      const char *why=0;
      if(file->TypeIs(file->SYMLINK))
	 why=_("source link not removed, the server cannot be asked where a link on the target points");
      else
      {
	 const FileInfo *answer=asked->FindByName(AskName(file));
	 const bool has_size=(answer && answer->Has(answer->SIZE));
	 // of an empty file FTP says that it is there, and gives no size
	 if(!answer || answer->TypeIs(answer->DIRECTORY) || !(has_size || answer->answered))
	    why=_("source file not removed, the server does not confirm the file on the target");
	 else if(!any_size && !file->Has(file->SIZE))
	    why=_("source file not removed, its size is not known");
	 else if(!any_size && file->size!=(has_size?answer->size:0))
	    why=_("source file not removed, the server gives another size for the target");
      }
      if(!why)
	 continue;
      eprintf("mirror: %s: %s\n",printable(dir_file(source_relative_dir,file->name)).get(),why);
      stats.error_count++;
      same->SubtractCurr();
      // No removal of a directory which holds it is tried: it has to stay, and
      // some servers remove a directory with what is in it.
      for(MirrorJob *m=this; m; m=m->parent_mirror)
	 m->remove_this_source_dir=false;
   }
}

// A server's chmod follows a symbolic link: the mode is not changed of what is,
// or may be, one. Nor does a directory get the mode of a file, unless this run
// has removed the directory: without the x bits nobody could enter it. That the
// file was sent does not tell, a temporary file may have been moved into it.
bool MirrorJob::MayChangeMode(const FileInfo *file,const char *name)
{
   // With --flat `name' is the base name, and `longname' has the path.
   const char *path=(FlagSet(TARGET_FLAT) && file->longname)?file->longname.get():name;
   if(InMarked(path) || (kept_modes && kept_modes->FindByName(name)))
      return false;
   const FileInfo *old=ModeEntry(name);
   if(old && old->TypeIs(old->SYMLINK))
   {
      if(target_is_local)
      {
	 struct stat st;
	 if(lstat(dir_file(target_dir,name),&st)==-1 || S_ISLNK(st.st_mode))
	    return false;
      }
      else if(!replaced_links || !replaced_links->FindByName(name))
	 return false;
      old=0;	// this run has put something else there
   }
   else if(old && old->TypeIs(old->DIRECTORY) && !file->TypeIs(file->DIRECTORY))
   {
      if(target_is_local && !script_only)
      {
	 struct stat st;
	 if(lstat(dir_file(target_dir,name),&st)==-1 || S_ISDIR(st.st_mode))
	    return false;
      }
      else if(!removed_dirs || !removed_dirs->FindByName(name))
	 return false;
      old=0;
   }
   if(target_is_local)
      return true;
   if((old && old->ambiguous) || (FileSet::FromTextLines(target_session->GetProto())
      && (file->DoubtfulMode() || (old && old->DoubtfulMode()))))
   {
      eprintf("mirror: %s: %s\n",printable(dir_file(target_relative_dir,name)).get(),
	 _("mode not changed, the listing leaves what it is in doubt"));
      stats.error_count++;
      return false;
   }
   return true;
}

void MirrorJob::ExcludeEmptyDir(const char *target_rel_dir)
{
   source_set->SubtractByName(basename_ptr(target_rel_dir));
}

/* root_transfer_count of child mirrors contains the value to add or
   subtract from transfer_count when doing "cd", "mkdir", "ls" on the source
   or target directories. This would prevent other mirrors (siblings, etc)
   from starting more jobs.

   root_transfer_count is initialized once in ctor, so that change of
   mirror:parallel-directories setting won't disbalance the count.
*/
void MirrorJob::MirrorStarted()
{
   if(!parent_mirror)
      return;
   transfer_count+=root_transfer_count;
}
void MirrorJob::MirrorFinished()
{
   if(!parent_mirror)
      return;
   assert(transfer_count>=root_transfer_count);
   transfer_count-=root_transfer_count;
}

void MirrorJob::HandleChdir(FileAccessRef& session, int &redirections)
{
   if(!session->IsOpen())
      return;
   int res=session->Done();
   if(res<0)
   {
      if(res==FA::NO_HOST)
      {
	 eprintf("mirror: %s\n",session->StrError(res));
	 stats.error_count++;
	 SomethingSkipped();
	 if(FlagSet(TARGET_FLAT))
	    root_mirror->flat_unknown=true;
	 MirrorFinished();
	 set_state(FINISHING);
	 return;
      }
      if(res==FA::FILE_MOVED)
      {
	 // cd to another url.
	 const char *loc_c=session->GetNewLocation();
	 int max_redirections=ResMgr::Query("xfer:max-redirections",0);
	 if(loc_c && max_redirections>0)
	 {
	    if(++redirections>max_redirections)
	       goto cd_err_normal;
	    eprintf(_("%s: received redirection to `%s'\n"),"mirror",loc_c);

	    xstring_c loc(loc_c);
	    ParsedURL u(loc,true,true,false);

	    bool is_file=(last_char(loc)!='/');
	    if(!u.proto)
	    {
	       FileAccess::Path new_cwd(session->GetNewCwd());
	       new_cwd.Change(0,is_file,loc);
	       session->PathVerify(new_cwd);
	       session->Roll();
	       return;
	    }
	    session->Close(); // loc_c is no longer valid.
	    session=FA::New(&u);
	    FileAccess::Path new_cwd(u.path,is_file,url::path_ptr(loc));
	    session->PathVerify(new_cwd);
	    return;
	 }
      }
   cd_err_normal:
      // No such directory on the target: nothing in it can be a link. One which
      // the parent's listing shows has to be entered, though.
      if(&session==&link_session && res==FA::NO_FILE && !target_dir_listed)
      {
	 target_links=new FileSet();
	 session->Close();
	 return;
      }
      if(session==target_session && (script_only || FlagSet(SCAN_ALL_FIRST)))
      {
	 xstring_c dir(session->GetFile());
	 session->Close();
	 session->Chdir(dir,false);
	 no_target_dir=true;
	 return;
      }
      if(session==source_session && create_target_dir
      && !FlagSet(NO_EMPTY_DIRS) && !skip_noaccess && parent_mirror)
      {
	 // create target dir even if failed to cd to source dir.
	 if(script)
	 {
	    ArgV args("mkdir");
	    args.Append(target_session->GetFileURL(target_dir));
	    xstring_ca cmd(args.CombineQuoted());
	    ScriptLine(cmd);
	 }
	 if(!script_only)
	 {
	    ArgV *a=new ArgV("mkdir");
	    a->Append(non_url_name(target_dir));
	    mkdirJob *mkj=new mkdirJob(target_session->Clone(),a);
	    a->CombineTo(mkj->cmdline);
	    JobStarted(mkj);
	 }
      }
      SomethingSkipped();
      if(FlagSet(TARGET_FLAT))
	 root_mirror->flat_unknown=true;
      eprintf("mirror: %s\n",session->StrError(res));
      stats.error_count++;
      MirrorFinished();
      set_state(FINISHING);
      source_session->Close();
      target_session->Close();
      return;
   }
   if(res==FA::OK)
      session->Close();
}
void MirrorJob::HandleListInfoCreation(const FileAccessRef& session,SMTaskRef<ListInfo>& list_info,const char *relative_dir)
{
   if(state!=GETTING_LIST_INFO)
      return;

   if(session==target_session && no_target_dir)
   {
      target_set=new FileSet();
      return;
   }

   session->RefuseLinks(AsksAboutLinks(session));
   list_info=session->MakeListInfo();
   if(list_info==0)
   {
      eprintf(_("mirror: protocol `%s' is not suitable for mirror\n"),
	       session->GetProto());
      MirrorFinished();
      set_state(FINISHING);
      return;
   }
   // What is changed is decided from the server's answer, not from the cache.
   const bool changes=(session==target_session?GuardsTarget():GuardsSource());
   list_info->UseCache(use_cache && !(changes && FileSet::FromTextLines(session->GetProto())));
   int need=FileInfo::ALL_INFO;
   if(FlagSet(IGNORE_TIME))
      need&=~FileInfo::DATE;
   if(FlagSet(IGNORE_SIZE))
      need&=~FileInfo::SIZE;
   list_info->Need(need);
   if(FlagSet(RETR_SYMLINKS))
      list_info->FollowSymlinks();

   list_info->SetExclude(relative_dir,top_exclude?top_exclude:exclude);
   list_info->Roll();
}

void MirrorJob::HandleListInfo(const FileAccessRef& session,SMTaskRef<ListInfo>& list_info,
   Ref<FileSet>& set,Ref<FileSet> *fsx)
{
   if(!list_info)
      return;
   if(!list_info->Done())
      return;
   if(list_info->Error())
   {
      eprintf("mirror: %s\n",list_info->ErrorText());
      stats.error_count++;
      SomethingSkipped();
      if(FlagSet(TARGET_FLAT))
	 root_mirror->flat_unknown=true;
      MirrorFinished();
      set_state(FINISHING);
      source_list_info=0;
      target_list_info=0;
      link_list_info=0;
      DontAskAboutLinks();
      return;
   }
   set=list_info->GetResult();
   Ref<FileSet> excluded(list_info->GetExcluded());
   // A FISH server lists "." in a directory, and nothing for a link which it
   // was asked not to list.
   const bool not_listed=(session->LinksRefused() && !strcmp(session->GetProto(),"fish")
      && !set->FindByName(".") && !(excluded && excluded->FindByName(".")));
   session->RefuseLinks(false);
   if(not_listed)
   {
      SkipThisDir(&session==&source_session?source_relative_dir:target_relative_dir);
      MirrorFinished();
      set_state(FINISHING);
      source_list_info=0;
      target_list_info=0;
      link_list_info=0;
      DontAskAboutLinks();
      return;
   }
   if(fsx)
   {
      *fsx=excluded.borrow();
      (*fsx)->ExcludeDots();
   }
   list_info=0;
   NoteRejectedLines(set.get(),&session==&source_session?source_relative_dir:target_relative_dir);
   if(FileSet::FromTextLines(session->GetProto()))
   {
      // over both: a line which the patterns leave out casts doubt as well
      set->MarkDoubtful(fsx?fsx->get():0);
      if(fsx)
	 (*fsx)->MarkDoubtful(set.get());
   }
   set->ExcludeDots(); // don't need .. and .
   if(&session==&source_session)
      NoteListedNames();
}

int   MirrorJob::Do()
{
   int	 res;
   int	 m=STALL;
   FileInfo *file;
   Job	 *j;

   switch(state)
   {
   case(INITIAL_STATE):
      remove_this_source_dir=(remove_source_dirs && source_dir.last_char()!='/'
	 && !marked_listing);
      first_round_flags=flags&(DEPTH_FIRST|NO_RECURSION);
      if(!strcmp(target_dir,".") || !strcmp(target_dir,"..") || (FlagSet(SCAN_ALL_FIRST) && parent_mirror))
	 create_target_dir=false;

      source_session->Chdir(source_dir);
      source_redirections=0;
      source_session->Roll();
      set_state(CHANGING_DIR_SOURCE);
      m=MOVED;
      /*fallthrough*/
   case(CHANGING_DIR_SOURCE):
      HandleChdir(source_session,source_redirections);
      if(state!=CHANGING_DIR_SOURCE)
	 return MOVED;
      if(source_session->IsOpen())
	 return m;

      source_dir.set(source_session->GetCwd().GetDirectory());

   pre_MAKE_TARGET_DIR:
   {
      if(!create_target_dir)
	 goto pre_CHANGING_DIR_TARGET;
      if(target_is_local)
      {
	 struct stat st;
	 if((FlagSet(RETR_SYMLINKS)?stat:lstat)(target_dir,&st)!=-1)
	 {
	    if(S_ISDIR(st.st_mode))
	    {
	       // try to enable write access
	       // only if not enabled as chmod can clear sgid flags on directories
	       if(!script_only && (st.st_mode!=(st.st_mode|0700)))
		  chmod(target_dir,st.st_mode|0700);
	       create_target_dir=false;
	       goto pre_CHANGING_DIR_TARGET;
	    }
	    else
	    {
	       Report(_("Removing old local file `%s'"),target_dir.get());
	       if(script)
	       {
		  ArgV args("rm");
		  args.Append(target_session->GetFileURL(target_dir));
		  xstring_ca cmd(args.CombineQuoted());
		  ScriptLine(cmd);
	       }
	       if(!script_only)
	       {
		  if(remove(target_dir)==-1)
		     eprintf("mirror: remove(%s): %s\n",target_dir.get(),strerror(errno));
	       }
	    }
	 }
      }

      if(FlagSet(DEPTH_FIRST))
	 goto pre_GETTING_LIST_INFO;

      if(target_relative_dir)
	 Report(_("Making directory `%s'"),target_relative_dir.get());
      bool mkdir_p=(parent_mirror==0 || parent_mirror->create_target_dir);
      if(script)
      {
	 ArgV args("mkdir");
	 if(mkdir_p)
	    args.Append("-p");
	 args.Append(target_session->GetFileURL(target_dir));
	 xstring_ca cmd(args.CombineQuoted());
	 ScriptLine(cmd);
	 if(script_only)
	    goto pre_CHANGING_DIR_TARGET;
      }
      target_session->Mkdir(target_dir,mkdir_p);
      set_state(MAKE_TARGET_DIR);
      m=MOVED;
   }
      /*fallthrough*/
   case(MAKE_TARGET_DIR):
      res=target_session->Done();
      if(res==FA::IN_PROGRESS)
	 return m;
      target_session->Close();
      create_target_dir=false;

   pre_CHANGING_DIR_TARGET:
      target_session->Chdir(target_dir);
      target_redirections=0;
      target_session->Roll();
      set_state(CHANGING_DIR_TARGET);
      m=MOVED;
      /*fallthrough*/
   case(CHANGING_DIR_TARGET):
      HandleChdir(target_session,target_redirections);
      if(state!=CHANGING_DIR_TARGET)
	 return MOVED;
      if(target_session->IsOpen())
	 return m;
      create_target_dir=false;

      target_dir.set(target_session->GetCwd().GetDirectory());

   pre_GETTING_LIST_INFO:
      target_links=0;
      if(NeedLinkList())
      {
	 link_session=target_session->Clone();
	 link_session->Chdir(target_dir);
	 link_redirections=0;
	 link_session->Roll();
	 set_state(CHANGING_DIR_LINKS);
	 return MOVED;
      }
   pre_GETTING_BOTH_LISTS:
      set_state(GETTING_LIST_INFO);
      m=MOVED;
      if(!source_set)
	 HandleListInfoCreation(source_session,source_list_info,source_relative_dir);
      if(!target_set && !create_target_dir
      // --flat enters the directories of the source depth first only.
      && (!FlagSet(DEPTH_FIRST) || (FlagSet(ONLY_EXISTING) && !FlagSet(TARGET_FLAT)))
      && !(FlagSet(TARGET_FLAT) && parent_mirror))
	 HandleListInfoCreation(target_session,target_list_info,target_relative_dir);
      if(state!=GETTING_LIST_INFO)
      {
	 source_list_info=0;
	 target_list_info=0;
      }
      return m;	  // give time to other tasks
   case(CHANGING_DIR_LINKS):
      HandleChdir(link_session,link_redirections);
      if(state!=CHANGING_DIR_LINKS)
	 return MOVED;
      if(link_session->IsOpen())
	 return m;
      if(!target_links)	   // else there is no directory
      {
	 link_list_info=link_session->MakeListInfo();
	 if(!link_list_info)
	 {
	    eprintf(_("mirror: protocol `%s' is not suitable for mirror\n"),
		     link_session->GetProto());
	    MirrorFinished();
	    set_state(FINISHING);
	    return MOVED;
	 }
	 link_list_info->UseCache(false);   // the server is asked, as it is now
	 link_list_info->Need(FileInfo::NAME|FileInfo::TYPE);
	 link_session->RefuseLinks(AsksAboutLinks(link_session));
	 link_list_info->Roll();
      }
      set_state(GETTING_LINK_LIST);
      m=MOVED;
      /*fallthrough*/
   case(GETTING_LINK_LIST):
      HandleListInfo(link_session,link_list_info,target_links);
      if(state!=GETTING_LINK_LIST)
	 return MOVED;
      if(link_list_info)
	 return m;
      link_session=0;
      goto pre_GETTING_BOTH_LISTS;

   case(GETTING_LIST_INFO):
      HandleListInfo(source_session,source_list_info,source_set,&source_set_excluded);
      HandleListInfo(target_session,target_list_info,target_set,&target_set_excluded);
      if(state!=GETTING_LIST_INFO)
	 return MOVED;
      if(source_list_info || target_list_info)
	 return m;

      MirrorFinished(); // leave room for transfers.

      MatchListedNames();
      SkipEntries();

      if(FlagSet(DEPTH_FIRST) && source_set && !target_set)
      {
	 // transfer directories first
	 InitSets();
	 to_transfer->Unsort();
	 to_transfer->SubtractNotDirs();
	 goto pre_WAITING_FOR_TRANSFER;
      }

      // now we have both target and source file sets.
      if(parent_mirror)
	 stats.dirs++;

      if(FlagSet(SCAN_ALL_FIRST) && parent_mirror)
      {
	 source_set->PrependPath(source_relative_dir);
	 if(root_mirror->source_set_recursive)
	    root_mirror->source_set_recursive->Merge(source_set);
	 else
	    root_mirror->source_set_recursive=source_set.borrow();
	 if(target_set) {
	    target_set->PrependPath(target_relative_dir);
	    if(root_mirror->target_set_recursive)
	       root_mirror->target_set_recursive->Merge(target_set);
	    else
	       root_mirror->target_set_recursive=target_set.borrow();
	 }
	 if(target_set_excluded) {
	    target_set_excluded->PrependPath(target_relative_dir);
	    if(root_mirror->target_set_excluded)
	       root_mirror->target_set_excluded->Merge(target_set_excluded);
	    else
	       root_mirror->target_set_excluded=target_set_excluded.borrow();
	 }
	 if(target_links) {
	    target_links->PrependPath(target_relative_dir);
	    if(root_mirror->target_links_below)
	       root_mirror->target_links_below->Merge(target_links);
	    else
	       root_mirror->target_links_below=target_links.borrow();
	 }
	 if(renamed) {
	    renamed->PrependPath(target_relative_dir);
	    if(root_mirror->renamed)
	       root_mirror->renamed->Merge(renamed);
	    else
	       root_mirror->renamed=renamed.borrow();
	 }
	 root_mirror->stats.dirs++;
	 transfer_count++; // parent mirror will decrement it.
	 goto pre_DONE;
      }

      if(source_set_recursive) {
	 source_set->Merge(source_set_recursive);
	 source_set_recursive=0;
      }
      if(target_set_recursive) {
	 target_set->Merge(target_set_recursive);
	 target_set_recursive=0;
      }
      SkipEntries();	   // in what --scan-all-first has merged
      InitSets();

      to_transfer->CountBytes(&bytes_to_transfer);
      if(parent_mirror)
	 parent_mirror->AddBytesToTransfer(bytes_to_transfer);

      to_rm->Count(&stats.del_dirs,&stats.del_files,&stats.del_symlinks,&stats.del_files);
      to_rm->rewind();
      to_rm_mismatched->Count(&stats.del_dirs,&stats.del_files,&stats.del_symlinks,&stats.del_files);
      to_rm_mismatched->rewind();

      target_set->Merge(target_set_excluded);
      target_set_excluded=0;

      set_state(TARGET_REMOVE_OLD_FIRST);
      goto TARGET_REMOVE_OLD_FIRST_label;

   pre_TARGET_MKDIR:
      if(!to_mkdir)
	 goto pre_WAITING_FOR_TRANSFER;
      to_mkdir->rewind();
      set_state(TARGET_MKDIR);
      m=MOVED;
      /*fallthrough*/
   case(TARGET_MKDIR):
      while((j=FindDoneAwaitedJob())!=0)
      {
	 JobFinished(j);
	 m=MOVED;
      }
      if(max_error_count>0 && stats.error_count>=max_error_count)
	 goto pre_FINISHING;
      while(transfer_count<parallel && state==TARGET_MKDIR)
      {
	 file=to_mkdir->curr();
	 if(!file)
	    goto pre_WAITING_FOR_TRANSFER;
	 to_mkdir->next();
	 if(!file->TypeIs(file->DIRECTORY))
	    continue;
	 if(script)
	 {
	    ArgV args("mkdir");
	    args.Append(target_session->GetFileURL(file->name));
	    xstring_ca cmd(args.CombineQuoted());
	    ScriptLine(cmd);
	 }
	 if(!script_only)
	 {
	    ArgV *a=new ArgV("mkdir");
	    a->Append(non_url_name(file->name));
	    mkdirJob *mkj=new mkdirJob(target_session->Clone(),a);
	    a->CombineTo(mkj->cmdline);
	    JobStarted(mkj);
	    m=MOVED;
	 }
      }
      break;

   pre_WAITING_FOR_TRANSFER:
      to_transfer->rewind();
      set_state(WAITING_FOR_TRANSFER);
      m=MOVED;
      /*fallthrough*/
   case(WAITING_FOR_TRANSFER):
      while((j=FindDoneAwaitedJob())!=0)
      {
	 TransferFinished(j);
	 m=MOVED;
      }
      if(max_error_count>0 && stats.error_count>=max_error_count)
	 goto pre_FINISHING;
      while(transfer_count<parallel && state==WAITING_FOR_TRANSFER)
      {
	 file=to_transfer->curr();
	 if(!file)
	 {
	    // go to the next step only when all transfers have finished
	    if(waiting_num>0)
	       break;
	    if(FlagSet(DEPTH_FIRST))
	    {
	       // we have been in the depth, don't go there again
	       SetFlags(DEPTH_FIRST,false);
	       SetFlags(NO_RECURSION,true);

	       // if we have not created any subdirs and there are only subdirs,
	       // then the directory would be empty - skip it.
	       // Where something was left out it is not empty in the source: it
	       // is not made, and -e does not remove it either.
	       // With --scan-all-first every directory counts as empty and
	       // nothing is done; that stays so.
	       if(FlagSet(NO_EMPTY_DIRS) && stats.dirs==0 && only_dirs
	       && (parent_mirror || !skipped_below || FlagSet(SCAN_ALL_FIRST)
		   || (target_is_local && create_target_dir)))
	       {
		  if(parent_mirror && !FlagSet(SCAN_ALL_FIRST) && SomethingLeftOut())
		     parent_mirror->LeaveAlone(basename_ptr(target_relative_dir),0,0);
		  else if(parent_mirror)
		     parent_mirror->ExcludeEmptyDir(target_relative_dir);
		  goto pre_FINISHING_FIX_LOCAL;
	       }

	       MirrorStarted();
	       goto pre_MAKE_TARGET_DIR;
	    }
	    goto pre_TARGET_REMOVE_OLD;
	 }
	 HandleFile(file);
	 to_transfer->next();
	 m=MOVED;
      }
      break;

   pre_TARGET_REMOVE_OLD:
      if(FlagSet(REMOVE_FIRST))
	 goto pre_TARGET_CHMOD;
      set_state(TARGET_REMOVE_OLD);
      m=MOVED;
      /*fallthrough*/
   case(TARGET_REMOVE_OLD):
   case(TARGET_REMOVE_OLD_FIRST):
   TARGET_REMOVE_OLD_FIRST_label:
      while((j=FindDoneAwaitedJob())!=0)
      {
	 JobFinished(j);
	 m=MOVED;
      }
      if(max_error_count>0 && stats.error_count>=max_error_count)
	 goto pre_FINISHING;
      while(transfer_count<parallel && (state==TARGET_REMOVE_OLD || state==TARGET_REMOVE_OLD_FIRST))
      {
	 file=0;
	 if(!file && state==TARGET_REMOVE_OLD_FIRST)
	 {
	    file=to_rm_mismatched->curr();
	    to_rm_mismatched->next();
	 }
	 if(!file && (state==TARGET_REMOVE_OLD || FlagSet(REMOVE_FIRST)))
	 {
	    file=to_rm->curr();
	    to_rm->next();
	 }
	 if(!file)
	 {
	    if(waiting_num>0)
	       break;
	    if(state==TARGET_REMOVE_OLD)
	       goto pre_TARGET_CHMOD;
	    goto pre_TARGET_MKDIR;
	 }
	 if(!FlagSet(DELETE))
	 {
	    if(FlagSet(REPORT_NOT_DELETED))
	    {
	       const char *target_name_rel=dir_file(target_relative_dir,file->name);
	       if(file->TypeIs(file->DIRECTORY))
		  Report(_("Old directory `%s' is not removed"),target_name_rel);
	       else
		  Report(_("Old file `%s' is not removed"),target_name_rel);
	    }
	    continue;
	 }
	 bool use_rmdir = (file->TypeIs(file->DIRECTORY)
			   && recursion_mode==RECURSION_NEVER);
	 if(script)
	 {
	    ArgV args(use_rmdir?"rmdir":"rm");
	    if(file->TypeIs(file->DIRECTORY) && !use_rmdir)
	       args.Append("-r");
	    args.Append(target_session->GetFileURL(file->name));
	    xstring_ca cmd(args.CombineQuoted());
	    ScriptLine(cmd);
	 }
	 if(script_only && file->TypeIs(file->DIRECTORY))
	    DirRemoved(file->name);
	 if(!script_only)
	 {
	    ArgV *args=new ArgV(use_rmdir?"rmdir":"rm");
	    args->Append(dir_file(".",file->name));
	    args->seek(1);
	    rmJob *j=new rmJob(target_session->Clone(),args);
	    args->CombineTo(j->cmdline);
	    JobStarted(j);
	    if(file->TypeIs(file->DIRECTORY))
	    {
	       removing_dirs.append(new Removal(j,file->name));
	       if(recursion_mode==RECURSION_NEVER)
		  j->Rmdir();
	       else
	       {
		  j->Recurse();
		  j->GuardListedPaths();  // the name is from a listing
	       }
	    }
	 }
	 const char *target_name_rel=dir_file(target_relative_dir,file->name);
	 if(file->TypeIs(file->DIRECTORY))
	    Report(_("Removing old directory `%s'"),target_name_rel);
	 else
	    Report(_("Removing old file `%s'"),target_name_rel);
      }
      break;

   pre_TARGET_CHMOD:
      if(FlagSet(NO_PERMS))
	 goto pre_FINISHING_FIX_LOCAL;

      to_transfer->rewind();
      if(FlagSet(TARGET_FLAT))
	 to_transfer->Sort(FileSet::BYNAME_FLAT);
      set_state(TARGET_CHMOD);
      m=MOVED;
      /*fallthrough*/
   case(TARGET_CHMOD):
      while((j=FindDoneAwaitedJob())!=0)
      {
	 JobFinished(j);
	 m=MOVED;
      }
      if(max_error_count>0 && stats.error_count>=max_error_count)
	 goto pre_FINISHING;
      while(transfer_count<parallel && state==TARGET_CHMOD)
      {
	 file=to_transfer->curr();
	 if(!file)
	    goto pre_FINISHING_FIX_LOCAL;
	 to_transfer->next();
	 if(file->TypeIs(file->SYMLINK))
	    continue;
	 if(!file->Has(file->MODE))
	    continue;
	 // --flat lists the files of all directories here, the skipped ones too
	 if(FlagSet(TARGET_FLAT) && FlagSet(ONLY_EXISTING)
	 && !file->TypeIs(file->DIRECTORY) && !ModeEntry(file->name))
	    continue;
	 mode_t mode_mask=get_mode_mask();
	 mode_t def_mode=(file->TypeIs(file->DIRECTORY)?0775:0664)&~mode_mask;
	 if(target_is_local && file->mode==def_mode)
	 {
	    struct stat st;
	    if(!target_is_local || lstat(dir_file(target_dir,file->name),&st)==-1)
	       continue;
	    if((st.st_mode&07777)==(file->mode&~mode_mask))
	       continue;
	 }
	 FileInfo *target=target_set->FindByName(file->name);
	 if(target && target->filetype==file->DIRECTORY && file->filetype==file->DIRECTORY
	 && target->mode==(file->mode&~mode_mask) && (target->mode&0200))
	    continue;
	 if(!MayChangeMode(file,file->name))
	    continue;
	 if(script)
	 {
	    ArgV args("chmod");
	    args.Append("-f");
	    args.Append(xstring::format("%03lo",(unsigned long)(file->mode&~mode_mask)));
	    args.Append(target_session->GetFileURL(file->name));
	    xstring_ca cmd(args.CombineQuoted());
	    ScriptLine(cmd);
	 }
	 if(!script_only)
	 {
	    ArgV *a=new ArgV("chmod");
	    a->Append(dir_file(".",file->name));
	    a->seek(1);
	    ChmodJob *cj=new ChmodJob(target_session->Clone(),
				 file->mode&~mode_mask,a);
	    a->CombineTo(cj->cmdline);
	    if(!target_is_local)
	       cj->GuardListedPaths();	// FISH is asked whether it is a link
	    // with -L the listing does not tell, so that is no surprise
	    if(FlagSet(RETR_SYMLINKS))
	       cj->PassOverLinks();
	    if(!verbose_report)
	       cj->BeQuiet(); // chmod is not supported on all servers; be quiet.
	    JobStarted(cj);
	    m=MOVED;
	 }
      }
      break;

   pre_FINISHING_FIX_LOCAL:
      if(target_is_local && !script_only)     // FIXME
      {
	 const bool flat=FlagSet(TARGET_FLAT);
	 to_transfer->Sort(FileSet::BYNAME_FLAT);
	 to_transfer->LocalUtime(target_dir,/*only_dirs=*/true,flat);
	 if(FlagSet(ALLOW_CHOWN))
	    to_transfer->LocalChown(target_dir,flat);
	 if(!FlagSet(NO_PERMS) && same)
	    same->LocalChmod(target_dir,get_mode_mask(),flat);
	 if(FlagSet(ALLOW_CHOWN) && same)
	    same->LocalChown(target_dir,flat);
      }
      if(remove_source_files)
	 KeepFlatSources();
      if(remove_source_files && (same || to_rm_src))
	 goto pre_SOURCE_REMOVING_SAME;
   pre_FINISHING:
      set_state(FINISHING);
      m=MOVED;
      /*fallthrough*/
   case(FINISHING):
      while((j=FindDoneAwaitedJob())!=0)
      {
	 JobFinished(j);
	 m=MOVED;
      }
      if(waiting_num>0)
	 break;

      // all jobs finished.
      if(remove_this_source_dir) {
	 // remove source directory once.
	 remove_this_source_dir=false;
	 if(script)
	 {
	    ArgV args("rmdir");
	    args.Append(source_session->GetFileURL(source_dir));
	    xstring_ca cmd(args.CombineQuoted());
	    ScriptLine(cmd);
	 }
	 if(!script_only)
	 {
	    ArgV *args=new ArgV("rmdir");
	    args->Append(source_dir);
	    args->seek(1);
	    rmJob *j=new rmJob(source_session->Clone(),args);
	    args->CombineTo(j->cmdline);
	    j->Rmdir();
	    JobStarted(j);
	 }
	 if(source_relative_dir)
	    Report(_("Removing source directory `%s'"),source_relative_dir.get());
	 m=MOVED;
	 break;
      }

      // all jobs finished and src dir removed, if needed.

      transfer_count++; // parent mirror will decrement it.
      if(parent_mirror)
	 parent_mirror->stats.Add(stats);
      else
      {
	 if(stats.HaveSomethingDone(flags) && on_change)
	 {
	    CmdExec *exec=new CmdExec(GetExecSession().Clone(),0);
	    AddWaiting(exec);
	    exec->FeedCmd(on_change);
	    exec->FeedCmd("\n");
	    set_state(LAST_EXEC);
	    break;
	 }
      }
      goto pre_DONE;

   pre_SOURCE_REMOVING_SAME:
      if(!AskTarget())
	 goto pre_SOURCE_REMOVING;
      set_state(ASKING_TARGET);
      m=MOVED;
      /*fallthrough*/
   case(ASKING_TARGET):
      while((j=FindDoneAwaitedJob())!=0)
      {
	 JobFinished(j);
	 m=MOVED;
      }
      // after an error what has not been answered is not confirmed
      if(ask_session && ask_session->Done()==FA::IN_PROGRESS)
	 break;
      KeepUnconfirmed();
      ask_session=0;
      asked=0;
   pre_SOURCE_REMOVING:
      if(!same)
	 same=to_rm_src.borrow();
      else if(to_rm_src)
	 same->Merge(to_rm_src);
      same->rewind();
      set_state(SOURCE_REMOVING_SAME);
      m=MOVED;
      /*fallthrough*/
   case(SOURCE_REMOVING_SAME):
      while((j=FindDoneAwaitedJob())!=0)
      {
	 JobFinished(j);
	 m=MOVED;
      }
      if(max_error_count>0 && stats.error_count>=max_error_count)
	 goto pre_FINISHING;
      while(transfer_count<parallel && state==SOURCE_REMOVING_SAME)
      {
	 file=same->curr();
	 same->next();
	 if(!file)
	    goto pre_FINISHING;
	 if(file->TypeIs(file->DIRECTORY))
	    continue;
	 if(script)
	 {
	    ArgV args("rm");
	    args.Append(source_session->GetFileURL(file->name));
	    xstring_ca cmd(args.CombineQuoted());
	    ScriptLine(cmd);
	 }
	 if(!script_only)
	 {
	    ArgV *args=new ArgV("rm");
	    args->Append(dir_file(".",file->name));
	    args->seek(1);
	    rmJob *j=new rmJob(source_session->Clone(),args);
	    args->CombineTo(j->cmdline);
	    JobStarted(j);
	 }
	 const char *source_name_rel=dir_file(source_relative_dir,file->name);
	 Report(_("Removing source file `%s'"),source_name_rel);
      }
      break;

   case(LAST_EXEC):
      while((j=FindDoneAwaitedJob())!=0)
      {
	 RemoveWaiting(j);
	 Delete(j);
	 m=MOVED;
      }
      if(waiting_num>0)
	 break;
   pre_DONE:
      set_state(DONE);
      m=MOVED;
      bytes_transferred=0;
      if(!parent_mirror && FlagSet(LOOP) && stats.HaveSomethingDone(flags) && !stats.error_count)
      {
	 PrintStatus(0,"");
	 if(ScriptIsOn(stdout))
	    printf("# ");
	 printf(_("Retrying mirror...\n"));
	 // counted above for a parent mirror, and a root mirror has none
	 transfer_count--;
	 stats.Reset();
	 source_set=0;
	 source_set_excluded=0;
	 target_set=0;
	 left_alone=0;
	 listed_names=0;
	 renamed=0;
	 flat_kept=0;
	 flat_excluded=0;
	 flat_unknown=false;
	 marked_listing=false;
	 marked_dirs=0;
	 flat_marked=false;
	 skipped_below=false;
	 unreadable_dirs=false;
	 kept_modes=0;
	 replaced_links=0;
	 removing_dirs.unset();
	 removed_dirs=0;
	 flat_twins=0;
	 target_links_below=0;
	 to_rm_src=0;
	 same=0;
	 // depth first has cleared and set these
	 SetFlags(DEPTH_FIRST|NO_RECURSION,false);
	 SetFlags(first_round_flags,true);
	 goto pre_GETTING_LIST_INFO;
      }
      // this was the last round
      if(FlagSet(LOOP))
	 ReportFlatTwins();
      /*fallthrough*/
   case(DONE):
      break;
   }
   // give direct parent priority over grand-parents.
   if(transfer_count<parallel && parent_mirror)
      m|=parent_mirror->Roll();
   return m;
}

MirrorJob::MirrorJob(MirrorJob *parent,
   FileAccess *source,FileAccess *target,
   const char *new_source_dir,const char *new_target_dir)
 :
   bytes_transferred(0), bytes_to_transfer(0),
   source_dir(new_source_dir), target_dir(new_target_dir),
   transfer_time_elapsed(0), root_transfer_count(0),
   verbose_report(0),
   parent_mirror(parent), root_mirror(parent?parent->root_mirror:this)
{

   source_session=source;
   target_session=target;
   // TODO: get rid of this.
   source_is_local=!strcmp(source_session->GetProto(),"file");
   target_is_local=!strcmp(target_session->GetProto(),"file");

   create_target_dir=true;
   no_target_dir=false;
   target_dir_listed=false;
   skipped_below=false;
   unreadable_dirs=false;
   flat_unknown=false;
   marked_listing=false;
   flat_marked=false;
   link_redirections=0;
   remove_this_source_dir=false;

   flags=0;
   first_round_flags=0;
   recursion_mode=RECURSION_ALWAYS;
   max_error_count=0;

   exclude=0;

   set_state(INITIAL_STATE);

   newer_than=NO_DATE;
   older_than=NO_DATE;
   size_range=0;

   script=0;
   script_only=false;
   script_needs_closing=false;
   script_error_count=0;

   use_cache=false;
   remove_source_files=false;
   remove_source_dirs=false;
   skip_noaccess=false;

   parallel=1;
   pget_n=1;
   pget_minchunk=0x10000;

   source_redirections=0;
   target_redirections=0;

   if(parent_mirror)
   {
      bool parallel_dirs=ResMgr::QueryBool("mirror:parallel-directories",0);
      // If parallel_dirs is true, allow parent mirror to continue
      // processing other directories, otherwise block it until we
      // get file sets and start transfers.
      // See also comment at MirrorJob::MirrorStarted().
      root_transfer_count=parallel_dirs?1:1024;

      // inherit flags and other things
      SetFlags(parent->flags,1);
      UseCache(parent->use_cache);

      SetExclude(parent->exclude);

      verbose_report=parent->verbose_report;
      newer_than=parent->newer_than;
      older_than=parent->older_than;
      size_range=parent->size_range;
      parallel=parent->parallel;
      pget_n=parent->pget_n;
      pget_minchunk=parent->pget_minchunk;
      remove_source_files=parent->remove_source_files;
      remove_source_dirs=parent->remove_source_dirs;
      skip_noaccess=parent->skip_noaccess;
      no_target_dir=parent->no_target_dir;
      recursion_mode=parent->recursion_mode;

      script=parent->script;
      script_needs_closing=false;
      script_name.set(parent->script_name);
      script_only=parent->script_only;

      max_error_count=parent->max_error_count;
   }
   MirrorStarted();
}

MirrorJob::~MirrorJob()
{
   DontAskAboutLinks();
   if(script && script_needs_closing)
      fclose(script);
}

void MirrorJob::va_Report(const char *fmt,va_list v)
{
   if(parent_mirror)
   {
      parent_mirror->va_Report(fmt,v);
      return;
   }

   if(verbose_report)
   {
      pid_t p=tcgetpgrp(fileno(stdout));
      if(p>0 && p!=getpgrp())
	 return;

      xstring& line=xstring::vformat(fmt,v);
      // the names in it must not break a line of the terminal or the script
      if(ScriptIsOn(stdout))
	 printf("# %s\n",printable(line).get());
      else if(isatty(fileno(stdout)))
	 printf("%s\n",printable(line).get());
      else
	 printf("%s\n",line.get());
      fflush(stdout);
   }
}

void MirrorJob::Report(const char *fmt,...)
{
   va_list v;
   va_start(v,fmt);

   va_Report(fmt,v);

   va_end(v);
}

extern "C" {
#include "parse-datetime.h"
}
void MirrorJob::SetNewerThan(const char *f)
{
   struct timespec ts;
   if(parse_datetime(&ts,f,0))
   {
      newer_than=ts.tv_sec;
      return;
   }
   struct stat st;
   if(stat(f,&st)==-1)
   {
      perror(f);
      return;
   }
   newer_than=st.st_mtime;
}
void MirrorJob::SetOlderThan(const char *f)
{
   struct timespec ts;
   if(parse_datetime(&ts,f,0))
   {
      older_than=ts.tv_sec;
      return;
   }
   struct stat st;
   if(stat(f,&st)==-1)
   {
      perror(f);
      return;
   }
   older_than=st.st_mtime;
}

mode_t MirrorJob::get_mode_mask()
{
   mode_t mode_mask=0;
   if(!FlagSet(ALLOW_SUID))
      mode_mask|=S_ISUID|S_ISGID;
   if(!FlagSet(NO_UMASK))
   {
      if(target_is_local)
      {
	 mode_t u=umask(022); // get+set
	 umask(u);	      // retore
	 mode_mask|=u;
      }
      else
	 mode_mask|=022;   // sane default.
   }
   return mode_mask;
}

void MirrorJob::Fg()
{
   Job::Fg();
   source_session->SetPriority(1);
   target_session->SetPriority(1);
}
void MirrorJob::Bg()
{
   source_session->SetPriority(0);
   target_session->SetPriority(0);
   Job::Bg();
}

MirrorJob::Statistics::Statistics()
{
   Reset();
   error_count=0;
   bytes=0;
   time=0;
}
void MirrorJob::Statistics::Reset()
{
   tot_files=new_files=mod_files=del_files=
   tot_symlinks=new_symlinks=mod_symlinks=del_symlinks=
   dirs=del_dirs=0;
}
void MirrorJob::Statistics::Add(const Statistics &s)
{
   tot_files   +=s.tot_files;
   new_files   +=s.new_files;
   mod_files   +=s.mod_files;
   del_files   +=s.del_files;
   tot_symlinks+=s.tot_symlinks;
   new_symlinks+=s.new_symlinks;
   mod_symlinks+=s.mod_symlinks;
   del_symlinks+=s.del_symlinks;
   dirs        +=s.dirs;
   del_dirs    +=s.del_dirs;
   error_count +=s.error_count;
   bytes       +=s.bytes;
   time	       +=s.time;
}
bool MirrorJob::Statistics::HaveSomethingDone(unsigned flags)
{
   bool del=(flags&MirrorJob::DELETE);
   return new_files|mod_files|(del_files*del)|new_symlinks|mod_symlinks|(del_symlinks*del)|(del_dirs*del);
}

const char *MirrorJob::SetScriptFile(const char *n)
{
   script_name.set(n);
   script_needs_closing=false;
   // A name of standard output or error, as /dev/stdout, means that stream:
   // opened again, a file would have two offsets, one overwriting the other.
   // It is not opened then, which would truncate it too.
   struct stat s;
   const bool found=strcmp(n,"-") && stat(n,&s)==0;
   if(!strcmp(n,"-") || (found && is_file_of(s,stdout)))
      script=stdout;
   else if(found && is_file_of(s,stderr))
      script=stderr;
   else
   {
      script=fopen(n,"w");
      if(!script)
	 return xstring::format("%s: %s",n,strerror(errno));
      setvbuf(script,NULL,_IOLBF,0);
      script_needs_closing=true;
   }
   return 0;
}

void MirrorJob::SetOnChange(const char *oc)
{
   on_change.set(oc);
}

const char *MirrorJob::AddPattern(Ref<PatternSet>& exclude,char opt,const char *optarg)
{
   if(!optarg || !*optarg)
      return _("pattern is empty");

   PatternSet::Type type=
      (opt=='x'||opt=='X'||opt=='\0'?PatternSet::EXCLUDE:PatternSet::INCLUDE);
   PatternSet::Pattern *pattern=0;
   if(opt=='x' || opt=='i')
   {
      Ref<PatternSet::Regex> rx(new PatternSet::Regex(optarg));
      if(rx->Error())
	 return xstring::get_tmp(rx->ErrorText());
      pattern=rx.borrow();
   }
   else if(opt=='X' || opt=='I')
   {
      pattern=new PatternSet::Glob(optarg);
   }
   if(!exclude)
   {
      const char *default_exclude=ResMgr::Query("mirror:exclude-regex",0);
      const char *default_include=ResMgr::Query("mirror:include-regex",0);

      // don't create default pattern set if not needed
      if(!pattern && !(default_exclude && *default_exclude))
	 return NULL;

      exclude=new PatternSet;
      /* Make default_exclude the first pattern so that it can be
       * overridden by --include later, and do that only when first
       * explicit pattern is for exclusion - otherwise all files are
       * excluded by default and no default exclusion is needed. */
      if(type==PatternSet::EXCLUDE && default_exclude && *default_exclude)
      {
	 exclude->Add(type,new PatternSet::Regex(default_exclude));
	 if(default_include && *default_include)
	    exclude->Add(PatternSet::INCLUDE,new PatternSet::Regex(default_include));
      }
   }
   if(pattern)
      exclude->Add(type,pattern);

   return NULL; // no error
}

const char *MirrorJob::AddPatternsFrom(Ref<PatternSet>& exclude,char opt,const char *file)
{
   FILE *f=fopen(file,"r");
   if(!f)
      return xstring::format("%s: %s",file,strerror(errno));

   xstring line;
   const char *err=0;
   int c;
   while(!feof(f)) {
      line.truncate();
      while((c=getc(f))!=EOF && c!='\n')
	 line.append(c);
      if(line.length()>0) {
	 err=AddPattern(exclude,opt,line);
	 if(err)
	    break;
      }
   }

   fclose(f);
   return err;
}

const char *MirrorJob::SetRecursionMode(const char *m)
{
   struct { const char name[8]; recursion_mode_t mode; } map[]={
      {"always", RECURSION_ALWAYS},
      {"never",  RECURSION_NEVER},
      {"missing",RECURSION_MISSING},
      {"newer",  RECURSION_NEWER},
   };
   unsigned i;
   for(i=0; i<sizeof(map)/sizeof(map[0]); i++) {
      if(!strcasecmp(m,map[i].name)) {
	 recursion_mode=map[i].mode;
	 return 0;
      }
   }
   xstring list(map[0].name);
   for(i=1; i<sizeof(map)/sizeof(map[0]); i++)
      list.append(", ").append(map[i].name);
   return xstring::format(_("%s must be one of: %s"),"--recursion",list.get());
}

CMD(mirror)
{
#define args (parent->args)
#define eprintf parent->eprintf
   enum {
      OPT_ALLOW_CHOWN,
      OPT_DELETE_FIRST,
      OPT_IGNORE_SIZE,
      OPT_IGNORE_TIME,
      OPT_LOOP,
      OPT_MAX_ERRORS,
      OPT_NO_DEREFERENCE,
      OPT_NO_SYMLINKS,
      OPT_NO_UMASK,
      OPT_OLDER_THAN,
      OPT_ONLY_MISSING,
      OPT_ONLY_EXISTING,
      OPT_PERMS,
      OPT_REMOVE_SOURCE_FILES,
      OPT_REMOVE_SOURCE_DIRS,
      OPT_SCRIPT,
      OPT_SCRIPT_ONLY,
      OPT_SIZE_RANGE,
      OPT_USE_CACHE,
      OPT_USE_PGET_N,
      OPT_SKIP_NOACCESS,
      OPT_ON_CHANGE,
      OPT_NO_EMPTY_DIRS,
      OPT_DEPTH_FIRST,
      OPT_ASCII,
      OPT_SCAN_ALL_FIRST,
      OPT_OVERWRITE,
      OPT_NO_OVERWRITE,
      OPT_RECURSION,
      OPT_UPLOAD_OLDER,
      OPT_TRANSFER_ALL,
      OPT_TARGET_FLAT,
      OPT_DELETE_EXCLUDED,
   };
   static const struct option mirror_opts[]=
   {
      {"delete",no_argument,0,'e'},
      {"allow-suid",no_argument,0,'s'},
      {"allow-chown",no_argument,0,OPT_ALLOW_CHOWN},
      {"include",required_argument,0,'i'},
      {"exclude",required_argument,0,'x'},
      {"include-glob",required_argument,0,'I'},
      {"exclude-glob",required_argument,0,'X'},
      {"include-rx-from",required_argument,0,'i'+'f'},
      {"exclude-rx-from",required_argument,0,'x'+'f'},
      {"include-glob-from",required_argument,0,'I'+'f'},
      {"exclude-glob-from",required_argument,0,'X'+'f'},
      {"only-newer",no_argument,0,'n'},
      {"no-recursion",no_argument,0,'r'},
      {"no-perms",no_argument,0,'p'},
      {"perms",no_argument,0,OPT_PERMS},
      {"no-umask",no_argument,0,OPT_NO_UMASK},
      {"continue",no_argument,0,'c'},
      {"reverse",no_argument,0,'R'},
      {"verbose",optional_argument,0,'v'},
      {"newer-than",required_argument,0,'N'},
      {"file",required_argument,0,'f'},
      {"directory",required_argument,0,'F'},
      {"older-than",required_argument,0,OPT_OLDER_THAN},
      {"size-range",required_argument,0,OPT_SIZE_RANGE},
      {"dereference",no_argument,0,'L'},
      {"no-dereference",no_argument,0,OPT_NO_DEREFERENCE},
      {"use-cache",no_argument,0,OPT_USE_CACHE},
      {"Remove-source-files",no_argument,0,OPT_REMOVE_SOURCE_FILES},
      {"Remove-source-dirs",no_argument,0,OPT_REMOVE_SOURCE_DIRS},
      {"Move",no_argument,0,OPT_REMOVE_SOURCE_DIRS},
      {"parallel",optional_argument,0,'P'},
      {"ignore-time",no_argument,0,OPT_IGNORE_TIME},
      {"ignore-size",no_argument,0,OPT_IGNORE_SIZE},
      {"only-missing",no_argument,0,OPT_ONLY_MISSING},
      {"only-existing",no_argument,0,OPT_ONLY_EXISTING},
      {"log",required_argument,0,OPT_SCRIPT},
      {"script",    required_argument,0,OPT_SCRIPT_ONLY},
      {"just-print",optional_argument,0,OPT_SCRIPT_ONLY},
      {"dry-run",   optional_argument,0,OPT_SCRIPT_ONLY},
      {"delete-first",no_argument,0,OPT_DELETE_FIRST},
      {"use-pget-n",optional_argument,0,OPT_USE_PGET_N},
      {"no-symlinks",no_argument,0,OPT_NO_SYMLINKS},
      {"loop",no_argument,0,OPT_LOOP},
      {"max-errors",required_argument,0,OPT_MAX_ERRORS},
      {"skip-noaccess",no_argument,0,OPT_SKIP_NOACCESS},
      {"on-change",required_argument,0,OPT_ON_CHANGE},
      {"no-empty-dirs",no_argument,0,OPT_NO_EMPTY_DIRS},
      {"depth-first",no_argument,0,OPT_DEPTH_FIRST},
      {"ascii",no_argument,0,OPT_ASCII},
      {"target-directory",required_argument,0,'O'},
      {"destination-directory",required_argument,0,'O'},
      {"scan-all-first",no_argument,0,OPT_SCAN_ALL_FIRST},
      {"overwrite",no_argument,0,OPT_OVERWRITE},
      {"no-overwrite",no_argument,0,OPT_NO_OVERWRITE},
      {"recursion",required_argument,0,OPT_RECURSION},
      {"upload-older",no_argument,0,OPT_UPLOAD_OLDER},
      {"transfer-all",no_argument,0,OPT_TRANSFER_ALL},
      {"flat",no_argument,0,OPT_TARGET_FLAT},
      {"delete-excluded",no_argument,0,OPT_DELETE_EXCLUDED},
      {0}
   };

   int opt;
   unsigned flags=0;
   int max_error_count=0;

   bool use_cache=false;

   FileAccessRef source_session;
   FileAccessRef target_session;

   int	 verbose=0;
   const char *newer_than=0;
   const char *older_than=0;
   Ref<Range> size_range;
   bool  remove_source_files=false;
   bool  remove_source_dirs=false;
   bool	 skip_noaccess=ResMgr::QueryBool("mirror:skip-noaccess",0);
   int	 parallel=-1;
   int	 use_pget=-1;
   bool	 reverse=false;
   bool	 script_only=false;
   bool	 no_empty_dirs=ResMgr::QueryBool("mirror:no-empty-dirs",0);
   const char *script_file=0;
   const char *on_change=0;
   const char *recursion_mode=0;
   bool single_file=false;
   bool single_dir=false;

   Ref<PatternSet> exclude;
   Ref<PatternSet> top_exclude;

   if(!ResMgr::QueryBool("mirror:set-permissions",0))
      flags|=MirrorJob::NO_PERMS;
   if(ResMgr::QueryBool("mirror:dereference",0))
      flags|=MirrorJob::RETR_SYMLINKS;
   if(ResMgr::QueryBool("mirror:overwrite",0))
      flags|=MirrorJob::OVERWRITE;

   const char *source_dir=NULL;
   const char *target_dir=NULL;
   // what the two point at when it is made here; on the heap, paths can be long
   xstring_c source_dir_buf,target_dir_buf;

   args->rewind();
   while((opt=args->getopt_long("esi:x:I:X:nrpcRvN:LP:af:F:O:",mirror_opts,0))!=EOF)
   {
      switch(opt)
      {
      case('e'):
	 flags|=MirrorJob::DELETE;
	 break;
      case('s'):
	 flags|=MirrorJob::ALLOW_SUID;
	 break;
      case(OPT_ALLOW_CHOWN):
	 flags|=MirrorJob::ALLOW_CHOWN;
	 break;
      case('a'):
	 flags|=MirrorJob::ALLOW_SUID|MirrorJob::ALLOW_CHOWN|MirrorJob::NO_UMASK;
	 break;
      case('r'):
	 recursion_mode="never";
	 break;
      case('n'):
	 flags|=MirrorJob::ONLY_NEWER;
	 break;
      case('p'):
	 flags|=MirrorJob::NO_PERMS;
	 break;
      case(OPT_PERMS):
	 flags&=~MirrorJob::NO_PERMS;
	 break;
      case('c'):
	 flags|=MirrorJob::CONTINUE;
	 break;
      case('x'):
      case('i'):
      case('X'):
      case('I'):
      {
	 const char *err=MirrorJob::AddPattern(exclude,opt,optarg);
	 if(err)
	 {
	    eprintf("%s: %s\n",args->a0(),err);
	    goto no_job;
	 }
	 break;
      }
      case('x'+'f'):
      case('i'+'f'):
      case('X'+'f'):
      case('I'+'f'):
      {
	 const char *err=MirrorJob::AddPatternsFrom(exclude,opt-'f',optarg);
	 if(err)
	 {
	    eprintf("%s: %s\n",args->a0(),err);
	    goto no_job;
	 }
	 break;
      }
      case('R'):
	 reverse=true;
	 break;
      case('L'):
	 flags|=MirrorJob::RETR_SYMLINKS;
	 break;
      case(OPT_NO_DEREFERENCE):
	 flags&=~MirrorJob::RETR_SYMLINKS;
	 break;
      case('v'):
	 if(optarg)
	    verbose=atoi(optarg);
	 else
	    verbose++;
	 if(verbose>1)
	    flags|=MirrorJob::REPORT_NOT_DELETED;
	 break;
      case('N'):
	 newer_than=optarg;
	 break;
      case('f'): // mirror for a single file (or glob pattern).
	 single_file=true;
	 /*fallthrough*/
      case('F'): // mirror for a single directory (or glob pattern).
      {
	 xstring pattern(basename_ptr(optarg));
	 if(opt=='F') {
	    single_dir=true;
	    if(pattern.last_char()!='/')
	       pattern.append('/');
	 }
	 if(!top_exclude)
	    top_exclude=new PatternSet();
	 top_exclude->Add(PatternSet::INCLUDE,new PatternSet::Glob(pattern));
	 const char *dir=dirname(optarg);
	 if(source_dir && strcmp(source_dir,dir)) {
	    eprintf(_("%s: multiple --file or --directory options must have the same base directory\n"),args->a0());
	    goto no_job;
	 }
	 if(!source_dir)
	 {
	    source_dir_buf.set(dir); // save the temp string
	    source_dir=source_dir_buf;
	 }
	 break;
      }
      case('O'):
	 target_dir=optarg;
	 break;
      case(OPT_OLDER_THAN):
	 older_than=optarg;
	 break;
      case(OPT_SIZE_RANGE):
	 size_range=new Range(optarg);
	 if(size_range->Error())
	 {
	    eprintf("%s: --size-range \"%s\": %s\n",
	       args->a0(),optarg,size_range->ErrorText());
	    goto no_job;
	 }
	 break;
      case(OPT_NO_UMASK):
	 flags|=MirrorJob::NO_UMASK;
	 break;
      case(OPT_USE_CACHE):
	 use_cache=true;
	 break;
      case(OPT_REMOVE_SOURCE_FILES):
	 remove_source_files=true;
	 break;
      case(OPT_REMOVE_SOURCE_DIRS):
	 remove_source_dirs=true;
	 break;
      case(OPT_IGNORE_TIME):
	 flags|=MirrorJob::IGNORE_TIME;
	 break;
      case(OPT_IGNORE_SIZE):
	 flags|=MirrorJob::IGNORE_SIZE;
	 break;
      case(OPT_ONLY_MISSING):
	 flags|=MirrorJob::IGNORE_TIME|MirrorJob::IGNORE_SIZE;
	 break;
      case('P'):
	 if(optarg)
	    parallel=atoi(optarg);
	 else
	    parallel=3;
	 break;
      case(OPT_USE_PGET_N):
	 if(optarg)
	    use_pget=atoi(optarg);
	 else
	    use_pget=3;
	 break;
      case(OPT_SCRIPT_ONLY):
	 script_only=true;
      case(OPT_SCRIPT):
	 script_file=optarg;
	 if(script_file==0)
	    script_file="-";
	 break;
      case(OPT_DELETE_FIRST):
	 flags|=MirrorJob::REMOVE_FIRST|MirrorJob::DELETE;
	 break;
      case(OPT_NO_SYMLINKS):
	 flags|=MirrorJob::NO_SYMLINKS;
	 break;
      case(OPT_LOOP):
	 flags|=MirrorJob::LOOP;
	 break;
      case(OPT_MAX_ERRORS):
	 max_error_count=atoi(optarg);
	 break;
      case(OPT_SKIP_NOACCESS):
	 skip_noaccess=true;
	 break;
      case(OPT_ON_CHANGE):
	 on_change=optarg;
	 break;
      case(OPT_ONLY_EXISTING):
	 flags|=MirrorJob::ONLY_EXISTING;
	 break;
      case(OPT_NO_EMPTY_DIRS):
	 no_empty_dirs=true;
	 break;
      case(OPT_DEPTH_FIRST):
	 flags|=MirrorJob::DEPTH_FIRST;
	 break;
      case(OPT_SCAN_ALL_FIRST):
	 flags|=MirrorJob::SCAN_ALL_FIRST|MirrorJob::DEPTH_FIRST;
	 break;
      case(OPT_ASCII):
	 flags|=MirrorJob::ASCII|MirrorJob::IGNORE_SIZE;
	 break;
      case(OPT_OVERWRITE):
	 flags|=MirrorJob::OVERWRITE;
	 break;
      case(OPT_NO_OVERWRITE):
	 flags&=~MirrorJob::OVERWRITE;
	 break;
      case(OPT_RECURSION):
	 recursion_mode=optarg;
	 break;
      case(OPT_UPLOAD_OLDER):
	 flags|=MirrorJob::UPLOAD_OLDER;
	 break;
      case(OPT_TRANSFER_ALL):
	 flags|=MirrorJob::TRANSFER_ALL;
	 break;
      case(OPT_TARGET_FLAT):
	 flags|=MirrorJob::TARGET_FLAT|MirrorJob::SCAN_ALL_FIRST|MirrorJob::DEPTH_FIRST;
	 break;
      case(OPT_DELETE_EXCLUDED):
	 flags|=MirrorJob::DELETE_EXCLUDED;
	 break;
      case('?'):
	 eprintf(_("Try `help %s' for more information.\n"),args->a0());
      no_job:
	 return 0;
      }
   }

   if(exclude && xstrcasecmp(recursion_mode,"never"))
   {
      /* Users usually don't want to exclude all directories when recursing */
      if(exclude->GetFirstType()==PatternSet::INCLUDE)
	 exclude->AddFirst(PatternSet::INCLUDE,new PatternSet::Regex("/$"));
   }

   /* add default exclusion if no explicit patterns were specified */
   if(!exclude)
      MirrorJob::AddPattern(exclude,'\0',0);

   args->back();

   const char *arg=args->getnext();
   if(arg)
   {
      if(source_dir)
      {
	 eprintf(_("%s: ambiguous source directory (`%s' or `%s'?)\n"),args->a0(),
	    source_dir,arg);
	 goto no_job;
      }
      source_dir=arg;
      ParsedURL source_url(source_dir);
      if(source_url.proto && source_url.path)
      {
	 source_session=FileAccess::New(&source_url);
	 if(!source_session)
	 {
	    eprintf("%s: %s\n",args->a0(),DummyNoProto::Message(source_url.proto));
	    goto no_job;
	 }
	 source_dir_buf.set(source_url.path);
	 source_dir=source_dir_buf;
      }
      arg=args->getnext();
      if(arg)
      {
	 if(target_dir)
	 {
	    eprintf(_("%s: ambiguous target directory (`%s' or `%s'?)\n"),args->a0(),
	       target_dir,arg);
	    goto no_job;
	 }
	 target_dir=arg;
	 ParsedURL target_url(target_dir);
	 if(target_url.proto && target_url.path)
	 {
	    target_session=FileAccess::New(&target_url);
	    if(!target_session)
	    {
	       eprintf("%s: %s\n",args->a0(),DummyNoProto::Message(target_url.proto));
	       goto no_job;
	    }
	    target_dir_buf.set(target_url.path);
	    target_dir=target_dir_buf;
	 }
	 if(last_char(arg)=='/' && basename_ptr(arg)[0]!='/' && last_char(source_dir)!='/')
	 {
	    // user wants source dir name appended.
	    const char *base=basename_ptr(source_dir);
	    if(base[0]!='/' && strcmp(base,basename_ptr(arg))) {
	       target_dir_buf.set(xstring::cat(target_dir,base,NULL));
	       target_dir=target_dir_buf;
	    }
	 }
      }
      else
      {
	 target_dir=basename_ptr(source_dir);
	 if(target_dir[0]=='/')
	    target_dir=".";
	 else if(target_dir[0]=='~') {
	    target_dir_buf.set(dir_file(".",target_dir));
	    target_dir=target_dir_buf;
	 }
      }
   }

   if(!source_dir) {
      if(ResMgr::QueryBool("mirror:require-source",0)) {
	 eprintf(_("%s: source directory is required (mirror:require-source is set)\n"),args->a0());
	 return 0;
      }
      source_dir=".";
   }
   if(!target_dir)
   {
      if(!reverse)
      {
	 const char *od=ResMgr::Query("xfer:destination-directory",parent->session->GetHostName());
	 if(od && *od)
	    target_dir=od;
      }
      if(!target_dir)
	 target_dir=".";
   }

   if(!reverse)
   {
      if(!source_session)
	 source_session=parent->session->Clone();
      if(!target_session)
	 target_session=FileAccess::New("file");
   }
   else //reverse
   {
      if(!source_session)
	 source_session=FileAccess::New("file");
      if(!target_session)
	 target_session=parent->session->Clone();
      flags|=MirrorJob::REVERSE;
   }

   if(no_empty_dirs)
      flags|=MirrorJob::NO_EMPTY_DIRS|MirrorJob::DEPTH_FIRST;

   if(recursion_mode && strcasecmp(recursion_mode,"always")
   && (flags&MirrorJob::DEPTH_FIRST)) {
      eprintf("%s: --recursion-mode=%s conflicts with other specified options\n",
	 args->a0(),recursion_mode);
      return 0;
   }

   // The second round would find the source empty, and remove what the first moved.
   if((flags&MirrorJob::LOOP) && (flags&MirrorJob::DELETE)
   && (remove_source_files || remove_source_dirs)) {
      eprintf("%s: %s\n",args->a0(),
	 _("--loop with --delete does not go with removing the source files"));
      return 0;
   }

   if(parallel<0) {
      int parallel1=ResMgr::Query("mirror:parallel-transfer-count",source_session->GetHostName());
      int parallel2=ResMgr::Query("mirror:parallel-transfer-count",target_session->GetHostName());
      if(parallel1>0)
	 parallel=parallel1;
      if(parallel2>0 && (parallel<0 || parallel>parallel2))
	 parallel=parallel2;
   }
   if(use_pget<0) {
      int use_pget1=ResMgr::Query("mirror:use-pget-n",source_session->GetHostName());
      int use_pget2=ResMgr::Query("mirror:use-pget-n",target_session->GetHostName());
      if(use_pget1>0)
	 use_pget=use_pget1;
      if(use_pget2>0 && (use_pget<0 || use_pget>use_pget2))
	 use_pget=use_pget2;
   }

   JobRef<MirrorJob> j(new MirrorJob(0,source_session.borrow(),target_session.borrow(),source_dir,target_dir));
   j->SetFlags(flags,1);
   j->SetVerbose(verbose);
   j->SetExclude(exclude.borrow());
   j->SetTopExclude(top_exclude.borrow());

   if(newer_than)
      j->SetNewerThan(newer_than);
   if(older_than)
      j->SetOlderThan(older_than);
   if(size_range)
      j->SetSizeRange(size_range.borrow());
   j->UseCache(use_cache);
   if(remove_source_files)
      j->RemoveSourceFiles();
   if(remove_source_dirs)
      j->RemoveSourceDirs();
   if(skip_noaccess)
      j->SkipNoAccess();
   if(parallel<0)
      parallel=0;
   if(parallel>64)
      parallel=64;   // a (in)sane limit.
   if(parallel)
      j->SetParallel(parallel);
   if(use_pget>1 && !(flags&MirrorJob::ASCII))
      j->SetPGet(use_pget);

   if(!recursion_mode && single_file && !single_dir)
      recursion_mode="never";

   if(recursion_mode) {
      const char *err=j->SetRecursionMode(recursion_mode);
      if(err) {
	 eprintf("%s: %s\n",args->a0(),err);
	 return 0;
      }
   }
   if(script_file)
   {
      const char *err=j->SetScriptFile(script_file);
      if(err)
      {
	 eprintf("%s: %s\n",args->a0(),err);
	 return 0;
      }
   }
   if(script_only)
   {
      j->ScriptOnly();
      if(!script_file)
	 j->SetScriptFile("-");
   }
   j->SetMaxErrorCount(max_error_count);
   if(on_change)
      j->SetOnChange(on_change);

   return j.borrow();

#undef args
}

#include "modconfig.h"
#ifndef MODULE_CMD_MIRROR
# define module_init cmd_mirror_module_init
#endif
CDECL void module_init()
{
   CmdExec::RegisterCommand("mirror",cmd_mirror,0,
      N_("\n"
	 "Mirror specified remote directory to local directory\n"
	 "\n"
	 " -R, --reverse          reverse mirror (put files)\n"
	 "Lots of other options are documented in the man page lftp(1).\n"
	 "\n"
	 "When using -R, the first directory is local and the second is remote.\n"
	 "If the second directory is omitted, basename of the first directory is used.\n"
	 "If both directories are omitted, current local and remote directories are used.\n"
	 "\n"
	 "See the man page lftp(1) for a complete documentation.\n"
      )
   );
}
