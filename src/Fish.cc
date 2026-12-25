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

#include <config.h>
#include <stddef.h>
#include "Fish.h"
#include "trio.h"
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <assert.h>
#include <time.h>
#include "ascii_ctype.h"
#include "LsCache.h"
#include "misc.h"
#include "log.h"
#include "ArgV.h"

#define super SSH_Access

#define max_buf 0x10000

// What the command line is told about a listing that did not come to its end.
#define LISTING_INTERRUPTED_TEXT _("the connection ended before the listing did")
// A server with a helper program of its own never sends the marker.
#define NO_END_MARKER _("the listing ended without its end marker (for a server with a helper program of its own, " \
   "fish:use-list-marker off accepts it, but removes a protection)")
#define NO_DATA_END_MARKER _("the data ended without its end marker (for a server with a helper program of its own, " \
   "fish:use-list-marker off accepts it, but removes a protection)")
// The output of "quote" cannot be asked for again, unlike the rest of a file.
#define OUTPUT_CUT _("the connection ended before the command's output did")
// How long a line "### 200" is, as such a program ends a listing.
static const size_t PLAIN_END_LEN=8;

// Whether a listing, a download or a "quote" sent now ends with a token of its
// own. The API's clones always ask for it, whatever the setting says.
bool Fish::UsesEndMarker() const
{
   return mark_list_end || ResMgr::QueryBool("fish:use-list-marker",hostname);
}

// Sets the error of a command line's listing that was cut short after some of
// its data; `said` is what ssh had to say about it, or null. Data that ends with
// a plain "### 200" line is what a helper program sends (or a name that looks
// so, with the connection lost right after it). Anything else was interrupted.
void Fish::ListingCutShort(const char *said)
{
   const bool unmarked=list_tail.ends_with("\n### 200\n") || list_tail.eq("### 200\n");
   listing_cut=unmarked?LISTING_UNMARKED:LISTING_INTERRUPTED;
   xstring why;
   if(said)
      why.vset(said,"; ",NULL);
   why.append(unmarked?NO_END_MARKER:LISTING_INTERRUPTED_TEXT);
   SetError(FATAL,why);
}

// What a continued upload answers when the file has not its size at the end.
#define SHORT_STORE "the server has not written all of the file"

void Fish::GetBetterConnection(int level)
{
   for(FA *fo=FirstSameSite(); fo!=0; fo=NextSameSite(fo))
   {
      Fish *o=(Fish*)fo; // we are sure it is Fish.

      if(!o->recv_buf)
	 continue;

      if(o->state!=CONNECTED || o->mode!=CLOSED)
      {
	 if(level<2)
	    continue;
	 if(!connection_takeover || (o->priority>=priority && !o->IsSuspended()))
	    continue;
	 o->Disconnect();
	 return;
      }

      if(level==0 && xstrcmp(real_cwd,o->real_cwd))
	 continue;

      // borrow the connection
      MoveConnectionHere(o);
      return;
   }
}

int Fish::Do()
{
   int m=STALL;
   int fd;

   // check if idle time exceeded
   if(mode==CLOSED && send_buf && idle_timer.Stopped())
   {
      LogNote(1,_("Closing idle connection"));
      Disconnect();
      return m;
   }

   if(Error())
      return m;

   // before connecting
   if(mode!=CLOSED && !eof && RefuseLineBreaks(0))
      return MOVED;

   if(!hostname)
      return m;

   if(send_buf && send_buf->Error())
   {
      Disconnect();
      return MOVED;
   }
   if(state!=CONNECTING_1)
      m|=HandleReplies();

   if(Error())
      return m;

   if(send_buf)
      timeout_timer.Reset(send_buf->EventTime());
   if(recv_buf)
      timeout_timer.Reset(recv_buf->EventTime());
   if(pty_send_buf)
      timeout_timer.Reset(pty_send_buf->EventTime());
   if(pty_recv_buf)
      timeout_timer.Reset(pty_recv_buf->EventTime());

   // check for timeout only if there should be connection activity.
   if(state!=DISCONNECTED && (state!=CONNECTED || !RespQueueIsEmpty())
   && mode!=CLOSED && CheckTimeout())
      return MOVED;

   if((state==FILE_RECV || state==FILE_SEND)
   && rate_limit==0)
      rate_limit=new RateLimit(hostname);

   switch(state)
   {
   case DISCONNECTED:
   {
      if(mode==CLOSED)
	 return m;
      if(mode==CONNECT_VERIFY)
	 return m;

      // walk through Fish classes and try to find identical idle session
      // first try "easy" cases of session take-over.
      for(int i=0; i<3; i++)
      {
	 if(i>=2 && (connection_limit==0 || connection_limit>CountConnections()))
	    break;
	 GetBetterConnection(i);
	 if(state!=DISCONNECTED)
	    return MOVED;
      }

      if(!ReconnectAllowed())
	 return m;

      if(!NextTry())
	 return MOVED;

      const char *shell=Query("shell",hostname);
      const char *init=xstring::cat("echo FISH:;",shell,NULL);
      const char *prog=Query("connect-program",hostname);
      if(!prog || !prog[0])
	 prog="ssh -a -x";
      ArgV args;
      if(user)
      {
	 args.Add("-l");
	 args.Add(user);
      }
      if(portname)
      {
	 args.Add("-p");
	 args.Add(portname);
      }
      args.Add(hostname);
      args.Add(init);
      xstring_ca cmd_q(args.CombineShellQuoted(0));
      xstring& cmd_str=xstring::cat(prog," ",cmd_q.get(),NULL);
      LogNote(9,"%s (%s)\n",_("Running connect program"),cmd_str.get());
      ssh=new PtyShell(cmd_str);
      ssh->UsePipes();
      state=CONNECTING;
      timeout_timer.Reset();
      m=MOVED;
   }
   case CONNECTING:
      fd=ssh->getfd();
      if(fd==-1)
      {
	 if(ssh->error())
	 {
	    SetError(FATAL,ssh->error_text);
	    return MOVED;
	 }
	 TimeoutS(1);
	 return m;
      }
      MakePtyBuffers();
      set_real_cwd("~");
      state=CONNECTING_1;
      m=MOVED;

   case CONNECTING_1:
      m|=HandleSSHMessage();
      if(state!=CONNECTING_1)
	 return MOVED;
      if(!received_greeting)
	 return m;

      SetupTranslation();

      Send("#FISH\n"
	   "TZ=GMT;export TZ;LC_ALL=C;export LC_ALL;"
	   "exec 2>&1;echo;start_fish_server;"
	   "echo '### 200'\n");
      PushExpect(EXPECT_FISH);
      Send("#VER 0.0.2\n"
	   "echo '### 000'\n");
      PushExpect(EXPECT_VER);
      if(home_auto==0)
      {
	 Send("#PWD\n"
	      "pwd; echo '### 200'\n");
	 PushExpect(EXPECT_PWD);
      }
      state=CONNECTED;
      m=MOVED;

   case CONNECTED:
      if(mode==CLOSED)
	 return m;
      if(home.path==0 && !RespQueueIsEmpty())
	 break;
      ExpandTildeInCWD();
      // Checked again as the names are sent: the home directory, which the server
      // says, is in them now, and the charset can make a line break.
      if(RefuseLineBreaks(ResMgr::Query("fish:charset",hostname)) || RefuseUnheldNames())
	 return MOVED;
      if(mode!=CHANGE_DIR && xstrcmp(cwd,real_cwd))
      {
	 if(xstrcmp(path_queue.LastString(),cwd))
	 {
	    xstring e;
	    EncodeName(cwd,e);
	    // "#" is no comment in every charset: what follows is quoted
	    Send("#CWD %s\n"
		 "cd %s; echo '### 000'\n",e.get(),e.get());
	    PushExpect(EXPECT_CWD);
	    PushDirectory(cwd);
	 }
	 if(!RespQueueIsEmpty())
	    break;
      }
      // A reply with an end marker of its own is read with no reply ahead of it.
      if((mode==LONG_LIST || mode==LIST || mode==RETRIEVE || mode==QUOTE_CMD)
      && !RespQueueIsEmpty() && UsesEndMarker())
	 break;
      SendMethod();
      if(mode==LONG_LIST || mode==LIST || mode==QUOTE_CMD)
      {
	 state=FILE_RECV;
	 m=MOVED;
	 break;
      }
      state=WAITING;
      m=MOVED;
   case WAITING:
      if(RespQueueSize()==1 && mode==RETRIEVE && !data_ended)
      {
	 state=FILE_RECV;
	 m=MOVED;
      }
      if(RespQueueSize()==1 && mode==STORE)
      {
	 state=FILE_SEND;
	 real_pos=pos;
	 m=MOVED;
      }
      if(RespQueueSize()==0)
      {
	 state=DONE;
	 m=MOVED;
      }
      break;
   case FILE_RECV:
   {
      const bool limited=(recv_buf->Size()>=rate_limit->BytesAllowedToGet());
      if(limited)
	 Timeout(1000);
      // The end marker has to get in, whatever the limit is.
      if(limited && !(end_marker && recv_buf->Size()<=(int)end_marker.length()))
	 recv_buf->Suspend();
      else if(recv_buf->Size()>=max_buf)
      {
	 recv_buf->Suspend();
	 m=MOVED;
      }
      else if(recv_buf->IsSuspended())
      {
	 recv_buf->Resume();
	 if(recv_buf->Size()>0 || (recv_buf->Size()==0 && recv_buf->Eof()))
	    m=MOVED;
      }
      break;
   }
   case FILE_SEND:
   case DONE:
      break;
   }
   return m;
}

void Fish::MoveConnectionHere(Fish *o)
{
   super::MoveConnectionHere(o);
   // the host of this session can be in another case: closures tell them apart
   SetupTranslation();
   rate_limit=o->rate_limit.borrow();
   path_queue.MoveHere(o->path_queue);
   RespQueue.move_here(o->RespQueue);
   timeout_timer.Reset(o->timeout_timer);
   set_real_cwd(o->real_cwd);
   end_marker.set(o->end_marker);   // goes with RespQueue
   list_at_bol=o->list_at_bol;
   state=CONNECTED;
   o->Disconnect();
   if(!home)
      set_home(home_auto);
   ResumeInternal();
}

void Fish::HandleTimeout()
{
   timed_out=true;
   super::HandleTimeout();
}

// A helper program ends its data with a plain "### 200" and waits for the next
// command. That line is kept back as long as it is the last thing that arrived.
bool Fish::HeldPlainEnd() const
{
   if(!end_marker || state!=FILE_RECV || (mode!=RETRIEVE && mode!=QUOTE_CMD) || !recv_buf)
      return false;
   const char *b;
   int len;
   recv_buf->Get(&b,&len);
   if(!b || len<(int)PLAIN_END_LEN || memcmp(b+len-PLAIN_END_LEN,"### 200\n",PLAIN_END_LEN))
      return false;
   // it sends as many bytes as the file has
   return mode==QUOTE_CMD || reply_size==NO_SIZE || real_pos+len-(off_t)PLAIN_END_LEN==reply_size;
}

void Fish::DisconnectLL()
{
   const bool plain_end=(timed_out && HeldPlainEnd());
   // Output of "quote" which has arrived, handed out or not, says that the
   // command ran: it is not sent again.
   const bool unread=(!RespQueueIsEmpty() && RespQueue[0]==EXPECT_QUOTE
      && (decoded.Size()>0 || (recv_buf && recv_buf->Size()>0)));
   const bool output_cut=(end_marker && mode==QUOTE_CMD && (data_given || unread));
   timed_out=false;
   data_ended=false;
   data_failed=false;
   super::DisconnectLL();
   // The end marker has not arrived: what was handed out is not the whole listing,
   // and a new one cannot go on where it stopped.
   if(end_marker && (mode==LONG_LIST || mode==LIST) && pos>0)
   {
      if(mark_list_end)
	 SetError(FATAL,"the connection ended before the listing did");
      else if(!Error())
	 ListingCutShort(0);
   }
   if(plain_end)
      SetError(FATAL,NO_DATA_END_MARKER);
   else if(output_cut && !Error())
      SetError(FATAL,OUTPUT_CUT);
   end_marker.set(0);
   DropDecoded();
   EmptyRespQueue();
   EmptyPathQueue();
   state=DISCONNECTED;
   if(mode==STORE)
      SetError(STORE_FAILED,0);
   home_auto.set(FindHomeAuto());
}

void Fish::Init()
{
   state=DISCONNECTED;
   max_send=0;
   eof=false;
   list_at_bol=true;
   listing_cut=LISTING_NOT_CUT;
   encode_file=true;
   data_ended=data_failed=data_partial=data_given=timed_out=false;
   reply_size=known_size=NO_SIZE;
}

Fish::Fish() : SSH_Access("FISH:")
{
   Init();
   Reconfig(0);
}

Fish::~Fish()
{
   Disconnect();
}

Fish::Fish(const Fish *o) : super(o)
{
   Init();
   Reconfig(0);
}

void Fish::Close()
{
   switch(state)
   {
   case(DISCONNECTED):
   case(CONNECTED):
   case(DONE):
      break;
   case(WAITING):
      if(mode==STORE || mode==RETRIEVE)
	 Disconnect();
      break;
   case(FILE_SEND):
      if(!RespQueueIsEmpty())
	 Disconnect();
      break;
   case(FILE_RECV):
   case(CONNECTING):
   case(CONNECTING_1):
      Disconnect();
   }
//    if(!RespQueueIsEmpty())
//       Disconnect(); // play safe.
   CloseExpectQueue();
   state=(recv_buf?CONNECTED:DISCONNECTED);
   eof=false;
   encode_file=true;
   super::Close();
   listing_cut=LISTING_NOT_CUT;	// after the Disconnect() above, which may set it
   data_ended=data_failed=data_given=false;
   reply_size=known_size=NO_SIZE;
   DropDecoded();
}

void Fish::Send(const char *format,...)
{
   va_list va;
   va_start(va,format);
   xstring& str=xstring::vformat(format,va);
   va_end(va);
   LogSend(5,str);
   send_buf->Put(str);
}

const char *Fish::SendCharset() const
{
   const char *charset=ResMgr::Query("fish:charset",hostname);
   const char *local=ResMgr::Query("file:charset",0);
   // as DirectedBuffer::SetTranslation() decides it
   if(!charset || !*charset || !local || !*local || !strcasecmp(local,charset))
      return 0;
   return charset;
}

// send_buf translates what SendCharset() says, which EncodeName() counts on.
// Both charsets and the host the closures are for can change under a connection.
// recv_buf is never translated, see recv_recoder.
void Fish::SetupTranslation()
{
   const char *charset=SendCharset();
   if(charset)
   {
      send_buf->SetTranslation(charset,false);
#ifdef HAVE_ICONV
      recv_recoder=new DataRecoder(charset,ResMgr::Query("file:charset",0),true);
#endif
   }
   else
   {
      // SetTranslation() would leave the old translator in place
      if(send_buf->GetTranslator())
	 send_buf->SetTranslator(0);
#ifdef HAVE_ICONV
      recv_recoder=0;
#endif
   }
}

bool Fish::Decodes() const
{
#ifdef HAVE_ICONV
   // the data of a file is left as it is
   return recv_recoder && mode!=RETRIEVE;
#else
   return false;
#endif
}

// More of a listing or of the output of "quote".
void Fish::DecodeData(const char *b,int len)
{
#ifdef HAVE_ICONV
   recv_recoder->PutTranslated(&decoded,b,len);
#endif
}

// True when the end of a listing or of the output has brought something more.
bool Fish::FinishDecoding()
{
#ifdef HAVE_ICONV
   if(!Decodes())
      return false;
   recv_recoder->Finish(&decoded);
#endif
   return decoded.Size()>0;
}

// A line of a reply in lftp's own charset. Each line stands for itself.
void Fish::DecodeLine(xstring &s)
{
#ifdef HAVE_ICONV
   if(!recv_recoder)
      return;
   Buffer out;
   recv_recoder->ResetTranslation();
   recv_recoder->PutTranslated(&out,s,s.length());
   recv_recoder->Finish(&out);
   const char *b;
   int len;
   out.Get(&b,&len);
   s.nset(b,len);
#endif
}

void Fish::DropDecoded()
{
   decoded.Empty();
#ifdef HAVE_ICONV
   if(recv_recoder)
      recv_recoder->ResetTranslation();
#endif
}

#ifdef HAVE_ICONV
// The length of "~" or "~name" ahead of a "/", which the shell expands only
// when it is not quoted.
static size_t TildeLength(const char *s,size_t len)
{
   if(!len || s[0]!='~')
      return 0;
   size_t i=1;
   while(i<len && (is_ascii_alnum(s[i]) || strchr("._-",s[i])))
      i++;
   return (i==len || s[i]=='/') ? i : 0;
}

// The word which a shell reads as the bytes of `s`, whatever they are, but for
// the first `bare` of them, which are left as they are.
static void SingleQuote(const char *s,size_t len,size_t bare,bool dot_slash,xstring &out)
{
   if(bare>len)
      bare=len;
   out.nset(s,bare);
   if(bare && bare==len)
      return;
   if(dot_slash)
      out.append("./");	 // a name is no option
   out.append('\'');
   for(size_t i=bare; i<len; i++)
   {
      if(s[i]=='\'')
	 out.append("'\"'\"'");	 // "\" does not survive every charset
      else
	 out.append(s[i]);
   }
   out.append('\'');
}

// True when no character of `name` is dropped or becomes ASCII ("?" too) in
// `charset`, and what is read back for the name is written the same way: the
// name in a listing has to reach the file. `sent` is the name as written.
static bool SameCharacters(const char *local,const char *charset,
			   const char *name,const xstring &sent)
{
   xstring a,b;
   if(DataRecoder::Convert(local,"UCS-4LE",name,strlen(name),a)!=1)
      return false;
   if(DataRecoder::Convert(charset,"UCS-4LE",sent,sent.length(),b)!=1)
      return false;
   if(a.eq(b))
      return true;
   // A decoder may join a letter and its accent (CP1258), and the letter it
   // makes of them may have a byte of its own.
   xstring whole;
   if(DataRecoder::Convert("UCS-4LE",charset,b,b.length(),whole)!=1 || !whole.eq(sent))
      return false;
   // one by one, as the lengths can differ
   for(size_t i=0; i<a.length(); i+=4)
   {
      xstring bytes,back,again;
      if(DataRecoder::Convert("UCS-4LE",charset,a+i,4,bytes)!=1
      || DataRecoder::Convert(charset,"UCS-4LE",bytes,bytes.length(),back)!=1
      || !back.length())
	 return false;
      if(back.length()==4 && !memcmp(back,a+i,4))
	 continue;
      for(size_t j=0; j<back.length(); j+=4)
      {
	 if(!(back[j]&0x80) && !back[j+1] && !back[j+2] && !back[j+3])
	    return false;
      }
      if(DataRecoder::Convert("UCS-4LE",charset,back,back.length(),again)!=1
      || !again.eq(bytes))
	 return false;
   }
   return true;
}
#endif //HAVE_ICONV

// Backslash quoting, done before the translation, does not hold in every
// charset. In Shift_JIS, Big5 or GBK the second byte of a character can be "|"
// or "\", which the shell of the server, in the C locale, acts on; and the "\"
// itself is translated from Shift_JIS, or to JOHAB. A word which the
// translation changes is quoted so that the bytes which arrive are one word.
bool Fish::EncodeName(const char *name,xstring &out,bool ls_arg) const
{
   if(ls_arg)
   {
      // as ArgV::CombineShellQuoted() does
      out.set("");
      for(const char *s=name; *s; s++)
      {
	 if(is_shell_special(*s))
	    out.append('\\');
	 out.append(*s);
      }
   }
   else
      out.set(shell_encode(name));

#ifdef HAVE_ICONV
   const char *charset=SendCharset();
   if(!charset)
      return true;
   const char *local=ResMgr::Query("file:charset",0);
   xstring got;
   const int res=DataRecoder::Convert(local,charset,out,out.length(),got);
   if(res<0)
      return true;   // no such conversion: send_buf sends the text as it is
   if(res && got.eq(out))
      return true;   // the translation leaves the word as it is
   const size_t len=strlen(name);
   xstring sent;
   if(DataRecoder::Convert(local,charset,name,len,sent)==1
   && SameCharacters(local,charset,name,sent))
   {
      // decided by the name, for the word here and for what has to arrive
      const size_t bare=(ls_arg?TildeLength(name,len):0);
      const bool dot_slash=(!ls_arg && name[0]=='-');
      xstring quoted,wanted;
      SingleQuote(name,len,bare,dot_slash,quoted);
      SingleQuote(sent,sent.length(),bare,dot_slash,wanted);
      // what send_buf will send has to be the bytes of the name, quoted
      if(DataRecoder::Convert(local,charset,quoted,quoted.length(),got)==1
      && got.eq(wanted))
      {
	 out.set(quoted);
	 return true;
      }
   }
   out.set("''");
   return false;
#else
   return true;
#endif //HAVE_ICONV
}

// The name as a listing is read when send_buf has written it.
const char *Fish::ListedName(const char *name,xstring &buf) const
{
#ifdef HAVE_ICONV
   const char *charset=SendCharset();
   if(!charset)
      return name;
   const char *local=ResMgr::Query("file:charset",0);
   xstring sent;
   if(HasLineBreak(name,charset) || !EncodeName(name,sent)
   || DataRecoder::Convert(local,charset,name,strlen(name),sent)!=1)
      return name;   // it is not sent, or not translated
   sent.append('\n');	 // a decoder can hold the last character back
   DataRecoder listing(charset,local);
   Buffer read;
   listing.PutTranslated(&read,sent,sent.length());
   const char *s;
   int len;
   read.Get(&s,&len);
   if(len<1)
      return name;
   buf.nset(s,len-1);
   return buf;
#else
   return name;
#endif //HAVE_ICONV
}

bool Fish::EncodeListArgs(const char *s,xstring &out) const
{
   bool held=true;
   xstring arg(""),word;
   out.set("");
   if(!s)
      return true;
   for( ; ; s++)
   {
      if(*s=='\\' && s[1])
	 arg.append(*++s);
      else if(*s && *s!=' ')
	 arg.append(*s);
      else
      {
	 held=EncodeName(arg,word,true) && held;
	 out.append(word);
	 if(!*s)
	    break;
	 out.append(' ');
	 arg.set("");
      }
   }
   return held;
}

bool Fish::RefuseUnheldNames()
{
   xstring e;
   bool held=true;
   // what the user typed after "quote" or "site" is sent as typed
   if(mode!=QUOTE_CMD)
   {
      if(!encode_file)
	 held=EncodeListArgs(file,e);
      else
	 held=(!file || EncodeName(file,e)) && (!file1 || EncodeName(file1,e));
   }
   // "cd" does not start from the working directory: it can leave a bad one
   if(mode!=CHANGE_DIR && mode!=CONNECT_VERIFY && cwd)
      held=held && EncodeName(cwd,e);
   // the text must not hold the name, as in RefuseLineBreaks()
   if(!held)
      SetError(FATAL,_("name has a character which fish:charset cannot hold"));
   return !held;
}

void Fish::SendArrayInfoRequests()
{
   const char *charset=ResMgr::Query("fish:charset",hostname);
   for(int i=fileset_for_info->curr_index(); i<fileset_for_info->count(); i++)
   {
      FileInfo *fi=(*fileset_for_info)[i];
      // a name that would end its command, or that cannot be sent, is left out:
      // the others are asked about
      xstring e;
      if(fi->need && (HasLineBreak(fi->name,charset) || !EncodeName(fi->name,e)))
	 fi->need=0;
      if(fi->need)
      {
	 Send("#INFO %s\n"
	      "ls -lLd %s; echo '### 200'\n",e.get(),e.get());
	 PushExpect(EXPECT_INFO);
      }
   }
}

void Fish::SendMethod()
{
   // e and e1 stand for file and file1; "quote" sends file as it was typed, and
   // the file of the user's "ls" holds its arguments
   xstring e_buf,e1_buf;
   if(mode==QUOTE_CMD)
      e_buf.set(shell_encode(file));
   else if(!encode_file)
      EncodeListArgs(file,e_buf);
   else if(file)
      EncodeName(file,e_buf);
   if(file1)
      EncodeName(file1,e1_buf);
   const char *e=file?e_buf.get():0;
   const char *e1=file1?e1_buf.get():0;
   switch((open_mode)mode)
   {
   case CHANGE_DIR:
      Send("#CWD %s\n"
	   "cd %s; echo '### 000'\n",e,e);
      PushExpect(EXPECT_CWD);
      PushDirectory(file);
      break;
   case LONG_LIST:
      SendList("ls -la",e);
      break;
   case LIST:
      SendList("ls -a",e);
      break;
   case RETRIEVE:
      SendRetrieve(e);
      break;
   case STORE:
      if(entity_size<0)
      {
	 SetError(NO_FILE,"Have to know file size before upload");
	 break;
      }
      // a retry of an upload of the whole file writes it again from the start
      if(may_rewrite)
	 pos=0;
      if(pos>entity_size)
      {
	 SetError(NO_ACCESS,_("cannot resume the upload: the file on the server is longer"));
	 break;
      }
      if(pos>0)
	 SendContinuedStore(e);
      else if(entity_size>0)
      {
	 Send("#STOR %lld %s\n"
	      "rest=%lld;file=%s;:>$file;echo '### 001';"
	      "if echo 1|head -c 1 -q ->/dev/null 2>&1;then "
		  "head -c $rest -q -|(cat>$file;cat>/dev/null);"
	      "else while [ $rest -gt 0 ];do "
		  "bs=4096;cnt=`expr $rest / $bs`;"
		  "[ $cnt -eq 0 ] && { cnt=1;bs=$rest; }; "
		  "n=`dd ibs=$bs count=$cnt 2>/dev/null|tee -a -- \"$file\"|wc -c`;"
		  "[ \"$n\" -le 0 ] && exit;"
		  "rest=`expr $rest - $n`; "
	      "done;fi;echo '### 200'\n",
	    (long long)entity_size,e,(long long)entity_size,e);
#if 0
	 // dd pays attension to read boundaries and reads wrong number
	 // of bytes when ibs>1. Have to use the inefficient ibs=1.
	 Send("#STOR %lld %s\n"
	      ">%s;echo '### 001';"
	      "dd ibs=1 count=%lld 2>/dev/null"
	      "|(cat>%s;cat>/dev/null);echo '### 200'\n",
	      (long long)entity_size,e,
	      e,
	      (long long)entity_size,
	      e);
#endif
      }
      else
      {
	 Send("#STOR %lld %s\n"
	      ">%s;echo '### 001';echo '### 200'\n",
	      (long long)entity_size,e,e);
      }
      PushExpect(EXPECT_STOR_PRELIMINARY);
      PushExpect(EXPECT_STOR);
      real_pos=pos;
      break;
   case ARRAY_INFO:
      SendArrayInfoRequests();
      break;
   case REMOVE:
      Send("#DELE %s\n"
	   "rm -f %s; echo '### 000'\n",e,e);
      PushExpect(EXPECT_DEFAULT);
      break;
   case REMOVE_DIR:
      Send("#RMD %s\n"
	   "rmdir %s; echo '### 000'\n",e,e);
      PushExpect(EXPECT_DEFAULT);
      break;
   case MAKE_DIR:
      Send("#MKD %s\n"
	   "mkdir %s; echo '### 000'\n",e,e);
      PushExpect(EXPECT_DEFAULT);
      break;
   case RENAME:
      SendTargetCommand("RENAME","mv",e,e1);
      break;
   case CHANGE_MODE:
      if(LinksRefused())
	 // chmod follows a symbolic link: the server is asked first
	 Send("#CHMOD %04o %s\n"
	      "if [ -h %s ]; then echo '%s'; else chmod %04o %s; fi; echo '### 000'\n",
	      chmod_mode,e,e,LFTP_LINK_REFUSED,chmod_mode,e);
      else
	 Send("#CHMOD %04o %s\n"
	      "chmod %04o %s; echo '### 000'\n",chmod_mode,e,chmod_mode,e);
      PushExpect(EXPECT_DEFAULT);
      break;
   case LINK:
      SendTargetCommand("LINK","ln",e,e1);
      break;
   case SYMLINK:
      SendTargetCommand("SYMLINK","ln -s",e,e1);
      break;
   case QUOTE_CMD:
   {
      // non-standard extension
      data_ended=data_failed=false;
      const bool marked=UsesEndMarker();
      if(marked)
	 MakeEndMarker();
      Send("#EXEC %s\n"
	   "%s; echo '%s'\n",e,file.get(),marked?end_marker.get():"### 200");
      PushExpect(EXPECT_QUOTE);
      real_pos=0;
      break;
   }
   case MP_LIST:
      SetError(NOT_SUPP);
      break;
   case CONNECT_VERIFY:
   case CLOSED:
      abort();
   }
}

// Sends the command which continues a file at the position `pos`. It appends, so
// the file has to be exactly that long: else it is refused and nothing changes.
// The comment differs from the one of "STOR", which a helper program would take
// for an upload of the whole file.
void Fish::SendContinuedStore(const char *e)
{
   const long long at=pos,size=entity_size;
   Send("#STORP %lld %lld %s\n"
	"rest=%lld;file=%s;"
	"if [ -f \"$file\" ] && [ $(wc -c <\"$file\") -eq %lld ] 2>/dev/null && true >>\"$file\";"
	"then echo '### 001';"
	"if echo 1|head -c 1 -q ->/dev/null 2>&1;then "
	    "head -c $rest -q -|(cat>>\"$file\";cat>/dev/null);"
	"else while [ $rest -gt 0 ];do "
	    "bs=4096;cnt=`expr $rest / $bs`;"
	    "[ $cnt -eq 0 ] && { cnt=1;bs=$rest; }; "
	    "n=`dd ibs=$bs count=$cnt 2>/dev/null|tee -a -- \"$file\"|wc -c`;"
	    "[ \"$n\" -le 0 ] && exit;"
	    "rest=`expr $rest - $n`; "
	"done;fi;"
	"[ $(wc -c <\"$file\") -eq %lld ] || echo '" SHORT_STORE "';"
	"echo '### 200';"
	"else echo 'cannot resume the upload: the file on the server is not %lld bytes long"
	" or cannot be written';echo '### 000';fi\n",
      at,size,e,size-at,e,at,size,at);
}

// Sends the command which answers with the file, from the block in which the
// offset `pos` is.
void Fish::SendRetrieve(const char *e)
{
   const int bs=0x1000;
   xstring comment,data;
   real_pos=(pos>0?pos-pos%bs:0);
   if(pos>0)
   {
      comment.setf("#RETRP %lld %s",(long long)real_pos,e);
      // non-standard extension
      data.setf("dd ibs=%d skip=%lld if=%s",bs,(long long)real_pos/bs,e);
   }
   else
   {
      comment.setf("#RETR %s",e);
      data.setf("cat %s",e);
   }
   data_ended=data_failed=false;
   // pos can be 0 again after data: FileCopy takes a resume below 4096 for a
   // server which cannot seek, and reads the file from its start once more.
   data_partial=(pos>0 || limit!=FILE_END || data_given);
   reply_size=NO_SIZE;
   if(entity_size>known_size)
      known_size=entity_size;
   if(!UsesEndMarker())
   {
      Send("%s\n"
	   "ls -lLd %s; echo '### 100'; %s%s; echo '### 200'\n",
	   comment.get(),e,data.get(),pos>0?" 2>/dev/null":"");
   }
   else
   {
      // Whatever else the command prints would be taken for a part of the file:
      // its status says that it failed, and the reason follows the data. The
      // braces keep the shell quiet about a command which is killed.
      MakeEndMarker();
      Send("%s\n"
	   "ls -lLd %s; echo '### 100'; { %s; } 2>/dev/null"
	   " || { echo '%s failed'; head -c 1 %s >/dev/null; }; echo '%s'\n",
	   comment.get(),e,data.get(),end_marker.get(),e,end_marker.get());
   }
   PushExpect(EXPECT_RETR_INFO);
   PushExpect(EXPECT_RETR);
}

// Sends "command e e1", which makes or replaces `file1`; e and e1 are encoded.
void Fish::SendTargetCommand(const char *name,const char *command,const char *e,const char *e1)
{
   if(TargetGuard()==GUARD_NONE)
   {
      Send("#%s %s %s\n"
	   "%s %s %s; echo '### 000'\n",name,e,e1,command,e,e1);
      PushExpect(EXPECT_DEFAULT);
      return;
   }
   // mv and ln put their entry inside a directory, and inside what a link to one
   // points at: the server is asked about the target in the same command. A "/"
   // at its end would follow the link that is asked about.
   xstring first,second,target;
   first.set(e);
   second.set(e1);
   size_t len=strlen(file1);
   while(len>1 && file1[len-1]=='/')
      len--;
   xstring plain;
   plain.nset(file1,len);
   EncodeName(plain,target);
   xstring test;
   if(TargetGuard()==GUARD_ABSENT)
      test.vset("[ -e ",target.get()," ] || [ -h ",target.get()," ]",NULL);
   else  // only a plain file may be replaced
      test.vset("[ -h ",target.get()," ] || { [ -e ",target.get()," ] && [ ! -f ",
		target.get()," ]; }",NULL);
   Send("#%s %s %s\n"
	"if %s; then echo '%s'; else %s %s %s; fi; echo '### 000'\n",
	name,first.get(),second.get(),test.get(),LFTP_TARGET_REFUSED,command,first.get(),second.get());
   PushExpect(EXPECT_DEFAULT);
}

// Sends a listing command. `e` is the argument as the command line has it.
void Fish::SendList(const char *ls,const char *e)
{
   xstring path,guard("");
   if(LinksRefused())
   {
      // The server is asked about the directory by its own path: a "/" at the
      // end would follow the link that is asked about.
      const char *dir=(file && file[0]) ? dir_file(cwd,file) : cwd.path.get();
      size_t len=strlen(dir);
      while(len>1 && dir[len-1]=='/')
	 len--;
      xstring plain;
      plain.nset(dir,len);
      EncodeName(plain,path);
      e=path;
      guard.vset("[ -h ",e," ] || ",NULL);
   }
   // Without a marker of its own nothing is waiting for one here: a marked
   // listing that is still being drained keeps its own.
   const bool marked=UsesEndMarker();
   if(marked)
   {
      list_at_bol=true;
      list_tail.set("");
      MakeEndMarker();
   }
   Send("#LIST %s\n"
	"%s%s %s; echo '%s'\n",e,guard.get(),ls,e,marked?end_marker.get():"### 200");
   PushExpect(EXPECT_DIR);
   real_pos=0;
}

// "### 200 " and 32 hex digits that nothing on the server can know beforehand:
// lftp's random() (seeded with time and pid only) with the system's random
// bytes, where there are any, on top.
void Fish::MakeEndMarker()
{
   unsigned char token[16];
   random_init();
   for(unsigned i=0; i<sizeof(token); i++)
      token[i]=random()/13%256;
   int fd=open("/dev/urandom",O_RDONLY);
   if(fd!=-1)
   {
      unsigned char more[sizeof(token)];
      if(read(fd,more,sizeof(more))==(int)sizeof(more))
      {
	 for(unsigned i=0; i<sizeof(token); i++)
	    token[i]^=more[i];
      }
      close(fd);
   }
   end_marker.set("### 200 ");
   for(unsigned i=0; i<sizeof(token); i++)
      end_marker.appendf("%02x",token[i]);
}

// How many bytes at the front of the buffer are certainly data: up to where the
// end marker is (then *full) or may be when more has arrived. A listing is made
// of lines, so only a whole line ends it; a file and the output of "quote" can
// end anywhere.
int Fish::MarkedDataSize(const char *b,int len,bool *full) const
{
   *full=false;
   const int mark_len=end_marker.length();
   const char *p=b;
   const char *const end=b+len;
   if(mode==RETRIEVE || mode==QUOTE_CMD)
   {
      while((p=(const char*)memchr(p,'#',end-p))!=0)
      {
	 const int have=end-p;
	 if(!memcmp(p,end_marker,have<mark_len?have:mark_len))
	 {
	    *full=(have>=mark_len);
	    return p-b;
	 }
	 // what may be the end line of a helper program, see HeldPlainEnd()
	 if(have==(int)PLAIN_END_LEN && !memcmp(p,"### 200\n",PLAIN_END_LEN))
	    return p-b;
	 p++;
      }
      return len;
   }
   bool bol=list_at_bol;
   while(p<end)
   {
      if(bol)
      {
	 const int have=end-p;
	 if(!memcmp(p,end_marker,have<mark_len?have:mark_len)
	 && (have<=mark_len || p[mark_len]=='\n'))
	 {
	    *full=(have>mark_len);
	    return p-b;
	 }
      }
      const char *nl=(const char*)memchr(p,'\n',end-p);
      if(!nl)
	 break;
      p=nl+1;
      bol=true;
   }
   return len;
}

int Fish::ReplyLogPriority(int code)
{
   if(code==-1)
      return 3;
   return 4;
}

int Fish::HandleReplies()
{
   int m=STALL;
   if(recv_buf==0)
      return m;
   // No more is read ahead than this: many short lines arrive faster than one
   // per step is handled. A line which is accepted fits, and what a transfer
   // collects (max_buf).
   recv_buf->SetMaxBuffered((max_buf>0x100000?max_buf:0x100000)+MAX_LINE_LENGTH);
   if(state==FILE_RECV) {
      const char *err;
      int err_len;
      pty_recv_buf->Get(&err,&err_len);
      if(err && err_len>0) {
	 const char *eol=(const char*)memchr(err,'\n',err_len);
	 if(LineTooLong(err,err_len,eol)) {
	    RefuseLongLine();
	    return MOVED;
	 }
	 if(eol) {
	    xstring &e=xstring::get_tmp(err,eol-err);
	    LogError(0,"%s",e.get());
	    // NO_FILE would say that there is nothing to list; a marked listing is
	    // still unfinished here, and ssh may be reporting a lost connection. The
	    // command line has handed out a part of it when pos is not 0.
	    const bool listing=(mode==LONG_LIST || mode==LIST);
	    if(listing && mark_list_end)
	       SetError(FATAL,e);
	    else if(listing && end_marker && pos>0)
	       ListingCutShort(e);
	    else
	       SetError(NO_FILE,e);
	    if(pty_recv_buf)
	       pty_recv_buf->Skip(eol-err+1);
	    return MOVED;
	 }
      }
      if(pty_recv_buf->Eof()) {
	 Disconnect();
	 return MOVED;
      }
      // Read() finds where a marked reply ends: what is here is data.
      if(end_marker)
	 return m;
      if(entity_size!=NO_SIZE && real_pos<entity_size)
	 return m;
      if(entity_size==NO_SIZE)
	 return m;
   }
   const char *b=0;
   int s=0;
   const char *eol=0;
   if(recv_buf->Size()>=5)
   {
      recv_buf->Get(&b,&s);
      eol=(const char*)memchr(b,'\n',s);
      if(LineTooLong(b,s,eol))
      {
	 RefuseLongLine();
	 return MOVED;
      }
   }
   // What ssh says goes with the reply too. It is local text, not in fish:charset.
   bool from_ssh=false;
   if(!eol)
   {
      pty_recv_buf->Get(&b,&s);
      if(b && s>0)
      {
	 eol=(const char*)memchr(b,'\n',s);
	 if(LineTooLong(b,s,eol))
	 {
	    RefuseLongLine();
	    return MOVED;
	 }
      }
      from_ssh=(eol!=0);
   }
   if(!eol)
   {
      if(recv_buf->Error())
      {
	 Disconnect();
	 return MOVED;
      }
      if(recv_buf->Eof())
      {
	 LogError(0,_("Peer closed connection"));
	 // Solaris' shell exists when is given with wrong directory
	 // The "cd" was not answered to its end, and the line can be ssh's. Whatever
	 // the mode is, a session with marked listings does not take it for an answer.
	 if(!RespQueueIsEmpty() && RespQueue[0]==EXPECT_CWD && message)
	    SetError(mark_list_end?FATAL:NO_FILE,message);
	 Disconnect();
	 m=MOVED;
      }
      return m;
   }

   m=MOVED;
   s=eol-b+1;
   line.nset(b,s-1);
   if(from_ssh)
      pty_recv_buf->Skip(s);
   else
      recv_buf->Skip(s);

   int code=-1;
   // The reply to the "ls" of a download comes before what the marker ends.
   if(end_marker && !(!RespQueueIsEmpty() && RespQueue[0]==EXPECT_RETR_INFO)) {
      // The reply being read ends with its own marker: every other line is
      // data, also one that looks like a reply code.
      if(line.eq(end_marker.get())) {
	 code=200;
	 end_marker.set(0);
      }
      else if(data_ended && line.length()==end_marker.length()+7
      && line.begins_with(end_marker) && line.ends_with(" failed")) {
	 // why it failed follows
	 LogRecv(4,line);
	 data_failed=true;
	 message.set(0);
	 return m;
      }
   } else if(s>7 && !memcmp(line,"### ",4)) {
      if(sscanf(line+4,"%3d",&code)!=1)
	 code=-1;
   }
   if(!from_ssh)
      DecodeLine(line);

   LogRecv(ReplyLogPriority(code),line);
   if(code==-1)
   {
      // The diagnostics of one reply (data and listings are not collected
      // here): after MAX_MESSAGE_LENGTH the rest is dropped.
      if(message==0)
	 message.set(line);
      else if(message.length()<=MAX_MESSAGE_LENGTH) {
	 message.append('\n');
	 message.append(line);
      }
      return m;
   }

   if(RespQueueIsEmpty())
   {
      LogError(3,_("extra server response"));
      message.set(0);
      return m;
   }
   expect_t e=RespQueue.next();

   bool keep_message=false;
   switch(e)
   {
   case EXPECT_FISH:
   case EXPECT_VER:
      /* nothing yet */
      break;;
   case EXPECT_PWD:
      // a name longer than a listing may give is not used (as in SFtp.cc)
      if(!message || message.length()>FileInfo::MAX_NAME_LENGTH)
	 break;
      home_auto.set(message);
      LogNote(9,"home set to %s\n",home_auto.get());
      PropagateHomeAuto();
      if(!home)
	 set_home(home_auto);
      cache->SetDirectory(this, home, true);
      break;
   case EXPECT_CWD: {
      xstring p;
      PopDirectory(&p);
      if(message==0)
      {
	 set_real_cwd(p);
	 if(mode==CHANGE_DIR && RespQueueIsEmpty())
	 {
	    cwd.Set(p);
	    eof=true;
	 }
	 cache->SetDirectory(this,p,true);
      }
      else
	 SetError(NO_FILE,message);
      break;
   }
   case EXPECT_RETR_INFO:
      if(message && is_ascii_digit(message[0]) && !strchr(message,':'))
      {
	 long long size_ll;
	 if(1==sscanf(message,"%lld",&size_ll))
	    reply_size=size_ll;
      }
      else if(message && message[0]!='#')
      {
	 Ref<FileInfo> fi(FileInfo::parse_ls_line(message,"GMT"));
	 if(!fi || !strncmp(message,"ls: ",4))
	 {
	    SetError(NO_FILE,message);
	    break;
	 }
	 if(fi->defined&fi->SIZE)
	    reply_size=fi->size;
	 entity_date=fi->date;	 // NO_DATE when the line gives none
	 if(opt_date)
	    *opt_date=entity_date;
      }
      // Before the size is passed on: FileCopy takes a file of which it has that
      // many bytes for complete, and asks for no more.
      if(end_marker && ShorterThanBefore())
	 break;
      if(reply_size!=NO_SIZE)
      {
	 entity_size=reply_size;
	 if(opt_size)
	    *opt_size=entity_size;
      }
      state=FILE_RECV;
      break;
   case EXPECT_INFO:
   {
      // The reply can be missing (empty message) or not an "ls -l" line
      // ("ls: nope: No such file or directory"), and a server may send more
      // replies than were asked for: never dereference a NULL here.
      Ref<FileInfo> new_info(message?FileInfo::parse_ls_line(message,"GMT"):0);
      FileInfo *fi=fileset_for_info->curr();
      while(fi && !fi->need)
	 fi=fileset_for_info->next();
      if(fi) {
	 if(new_info)
	    fi->Merge(*new_info);
	 else if(message)
	 {
	    // A line for a kind of entry that the parser drops: it exists.
	    Ref<FileInfo> other(FileInfo::parse_ls_special(message,message.length(),"GMT"));
	    if(other)
	       fi->special=true;
	 }
	 fi->need=0;
      }
      break;
   }
   case EXPECT_RETR:
      state=DONE;
      if(data_ended)
	 CheckDownloadEnd();
      if(!Error())
	 eof=true;
      break;
   case EXPECT_DIR:
   case EXPECT_QUOTE:
      eof=true;
      state=DONE;
      break;
   case EXPECT_DEFAULT:
      if(message)
	 SetError(message.eq(LFTP_LINK_REFUSED) || message.eq(LFTP_TARGET_REFUSED)
		  ?NO_ACCESS:NO_FILE,message);
      break;
   case EXPECT_STOR_PRELIMINARY:
      // a continued upload is not started on any other reply than the expected
      if(message || (pos>0 && code!=1))
      {
	 Disconnect();
	 SetError(pos>0?NO_ACCESS:NO_FILE,message?message.get():"cannot resume the upload");
      }
      break;
   case EXPECT_STOR:
      if(message)
      {
	 // The data ended before all of it was sent: a lost connection, after
	 // which the upload goes on.
	 const bool cut=(message.eq(SHORT_STORE) && real_pos<entity_size);
	 Disconnect();
	 if(!cut)
	    SetError(NO_FILE,message);
      }
      break;
   case EXPECT_IGNORE:
      break;
   }

   if(!keep_message)
      message.set(0);

   return m;
}
// The data of a download has ended, and real_pos says where in the file.
void Fish::CheckDownloadEnd()
{
   if(data_failed)
   {
      xstring why;
      why.set(_("the server could not read the whole file"));
      if(message)
	 why.vappend(": ",message.get(),NULL);
      SetError(NO_ACCESS,why);
      return;
   }
   if(reply_size!=NO_SIZE && real_pos<reply_size)
      SetError(FATAL,xstring::format(_("only %lld of the %lld bytes of the file arrived"),
	 (long long)real_pos,(long long)reply_size));
}

// The rest of a file, or a piece of it, goes with what is already there: a file
// which became shorter is not taken for it.
bool Fish::ShorterThanBefore()
{
   if(!data_partial || known_size==NO_SIZE || reply_size==NO_SIZE)
      return false;
   off_t wanted=known_size;
   if(limit!=FILE_END && limit<wanted)
      wanted=limit;
   if(reply_size>=wanted)
      return false;
   SetError(FATAL,xstring::format(_("the file is shorter than it was: %lld bytes, %lld before"),
      (long long)reply_size,(long long)known_size));
   return true;
}

void Fish::PushExpect(expect_t e)
{
   RespQueue.push(e);
}
void Fish::CloseExpectQueue()
{
   int count=RespQueue.count();
   for(int i=0; i<count; i++)
   {
      switch(RespQueue[i])
      {
      case EXPECT_IGNORE:
      case EXPECT_FISH:
      case EXPECT_VER:
      case EXPECT_PWD:
      case EXPECT_CWD:
	 break;
      case EXPECT_INFO:
      case EXPECT_DIR:
      case EXPECT_DEFAULT:
	 RespQueue[i]=EXPECT_IGNORE;
	 break;
      case EXPECT_QUOTE:
      case EXPECT_RETR_INFO:
      case EXPECT_RETR:
      case EXPECT_STOR_PRELIMINARY:
      case EXPECT_STOR:
	 Disconnect();
	 break;
      }
   }
}

const char *memstr(const char *mem,size_t len,const char *str)
{
   size_t str_len=strlen(str);
   while(len>=str_len)
   {
      if(!memcmp(mem,str,str_len))
	 return mem;
      mem++;
      len--;
   }
   return 0;
}

// The last bytes of a listing: whether a plain "### 200" line ends it.
void Fish::KeepListTail(const char *b,int len)
{
   if(mode!=LIST && mode!=LONG_LIST)
      return;
   // one byte more than the plain end line: it must start a line
   const size_t keep=PLAIN_END_LEN+1;
   const size_t n=(size_t(len)<keep?len:keep);
   list_tail.append(b+len-n,n);
   if(list_tail.length()>keep)
      list_tail.set_substr(0,list_tail.length()-keep,"");
}

int Fish::Read(Buffer *buf,int size)
{
   if(Error())
      return error_code;
   if(mode==CLOSED)
      return 0;
   if(state==DONE)
      return 0;	  // eof
   if(state==FILE_RECV && real_pos>=0)
   {
      const char *buf1;
      int size1;
      bool pending;
   get_again:
      // what has been decoded goes first
      pending=(decoded.Size()>0);
      if(pending)
	 decoded.Get(&buf1,&size1);
      else
      {
	 if(recv_buf->Size()==0 && recv_buf->Error())
	 {
	    Disconnect();
	    return DO_AGAIN;
	 }
	 recv_buf->Get(&buf1,&size1);
	 if(buf1==0) // eof
	 {
	    Disconnect();
	    return DO_AGAIN;
	 }
	 if(size1==0)
	    return DO_AGAIN;
	 if(end_marker)
	 {
	    bool full;
	    size1=MarkedDataSize(buf1,size1,&full);
	    if(size1==0)
	    {
	       if(full)
	       {
		  if(FinishDecoding())
		     goto get_again;
		  data_ended=true;
		  state=WAITING;
		  // what a small net:limit-rate has stopped follows the data
		  recv_buf->Resume();
		  if(HandleReplies()==MOVED)
		     current->Timeout(0);
	       }
	       else if(recv_buf->Eof())
		  Disconnect();
	       return DO_AGAIN;
	    }
	 }
	 else if(entity_size!=NO_SIZE && real_pos<entity_size)
	 {
	    if(real_pos+size1>entity_size)
	       size1=entity_size-real_pos;
	 }
	 else
	 {
	    const char *end=memstr(buf1,size1,"### ");
	    if(end)
	    {
	       size1=end-buf1;
	       if(size1==0)
	       {
		  if(FinishDecoding())
		     goto get_again;
		  state=WAITING;
		  if(HandleReplies()==MOVED)
		     current->Timeout(0);
		  return DO_AGAIN;
	       }
	    }
	    else
	    {
	       for(int j=0; j<3; j++)
		  if(size1>0 && buf1[size1-1]=='#')
		     size1--;
	       if(size1==0 && recv_buf->Eof())
	       {
		  Disconnect();
		  return DO_AGAIN;
	       }
	    }
	 }
	 if(size1>0 && Decodes())
	 {
	    DecodeData(buf1,size1);
	    // the decoder can hold what it has not given out, as half a character
	    data_given=true;
	    if(end_marker)
	    {
	       list_at_bol=(buf1[size1-1]=='\n');
	       KeepListTail(buf1,size1);
	    }
	    recv_buf->Skip(size1);
	    goto get_again;
	 }
      }

      int bytes_allowed=rate_limit->BytesAllowedToGet();
      if(size1>bytes_allowed)
	 size1=bytes_allowed;
      if(size1==0)
	 return DO_AGAIN;
      if(norest_manual && real_pos==0 && pos>0)
	 return DO_AGAIN;
      if(real_pos<pos)
      {
	 off_t to_skip=pos-real_pos;
	 if(to_skip>size1)
	    to_skip=size1;
	 if(pending)
	    decoded.Skip(to_skip);
	 else
	 {
	    list_at_bol=(buf1[to_skip-1]=='\n');
	    recv_buf->Skip(to_skip);
	 }
	 real_pos+=to_skip;
	 goto get_again;
      }
      if(size>size1)
	 size=size1;
      if(pending)
	 size=buf->MoveDataHere(&decoded,size);
      else
      {
	 const bool ends_line=(size>0 && buf1[size-1]=='\n');   // before the buffers move
	 if(end_marker && size>0)
	    KeepListTail(buf1,size);
	 size=buf->MoveDataHere(recv_buf,size);
	 if(size>0)
	    list_at_bol=ends_line;
      }
      if(size<=0)
	 return DO_AGAIN;
      pos+=size;
      real_pos+=size;
      data_given=true;
      rate_limit->BytesGot(size);
      TrySuccess();
      return size;
   }
   return DO_AGAIN;
}

int Fish::Write(const void *buf,int size)
{
   if(mode!=STORE)
      return(0);

   Resume();
   Do();
   if(Error())
      return(error_code);

   if(state!=FILE_SEND || rate_limit==0)
      return DO_AGAIN;

   {
      int allowed=rate_limit->BytesAllowedToPut();
      if(allowed==0)
	 return DO_AGAIN;
      if(size+send_buf->Size()>allowed)
	 size=allowed-send_buf->Size();
   }
   if(size+send_buf->Size()>0x4000)
      size=0x4000-send_buf->Size();
   if(pos+size>entity_size)
   {
      size=entity_size-pos;
      // tried to write more than originally requested. Make it retry with Open:
      if(size==0)
	 return STORE_FAILED;
   }
   if(size<=0)
      return 0;
   // The data of a file is not translated to fish:charset: the server reads as
   // many bytes as the local file has, and runs what comes after them.
   if(send_buf->GetTranslator())
   {
      // unlike Put(), PutRaw() does not wake the buffer up
      if(send_buf->Size()==0)
	 current->Timeout(0);
      send_buf->PutRaw((const char*)buf,size);
   }
   else
      send_buf->Put((const char*)buf,size);
   TrySuccess();
   rate_limit->BytesPut(size);
   pos+=size;
   real_pos+=size;
   return(size);
}
int Fish::Buffered()
{
   if(send_buf==0)
      return 0;
   return send_buf->Size();
}
int Fish::StoreStatus()
{
   if(Error())
      return error_code;
   if(state!=FILE_SEND)
      return IN_PROGRESS;
   if(real_pos!=entity_size)
   {
      Disconnect();
      return IN_PROGRESS;
   }
   if(RespQueueSize()==0)
      return OK;
   return IN_PROGRESS;
}

int Fish::Done()
{
   if(mode==CLOSED)
      return OK;
   if(Error())
      return error_code;
   if(eof || state==DONE)
      return OK;
   if(mode==CONNECT_VERIFY)
      return OK;
   return IN_PROGRESS;
}

void Fish::SuspendInternal()
{
   super::SuspendInternal();
   if(recv_buf)
      recv_buf->SuspendSlave();
   if(send_buf)
      send_buf->SuspendSlave();
}
void Fish::ResumeInternal()
{
   if(recv_buf)
      recv_buf->ResumeSlave();
   if(send_buf)
      send_buf->ResumeSlave();
   super::ResumeInternal();
}

const char *Fish::CurrentStatus()
{
   switch(state)
   {
   case DISCONNECTED:
      if(!ReconnectAllowed())
	 return DelayingMessage();
      return _("Not connected");
   case CONNECTING:
      if(ssh && ssh->status)
	 return ssh->status;
   case CONNECTING_1:
      return _("Connecting...");
   case CONNECTED:
      return _("Connected");
   case WAITING:
      return _("Waiting for response...");
   case FILE_RECV:
      return _("Receiving data");
   case FILE_SEND:
      return _("Sending data");
   case DONE:
      return _("Done");
   }
   return "";
}

bool Fish::SameSiteAs(const FileAccess *fa) const
{
   if(!SameProtoAs(fa))
      return false;
   Fish *o=(Fish*)fa;
   return(!xstrcasecmp(hostname,o->hostname) && !xstrcmp(portname,o->portname)
   && !xstrcmp(user,o->user) && !xstrcmp(pass,o->pass));
}

bool Fish::SameLocationAs(const FileAccess *fa)	const
{
   if(!SameSiteAs(fa))
      return false;
   Fish *o=(Fish*)fa;
   if(xstrcmp(cwd,o->cwd))
      return false;
   return true;
}

void Fish::Reconfig(const char *name)
{
   super::Reconfig(name);
   // What was listed with the setting off may have been cut short by a name.
   if(!xstrcmp(name,"fish:use-list-marker"))
      cache->ForgetSite(this);
   if((!xstrcmp(name,"fish:charset") || !xstrcmp(name,"file:charset"))
   && recv_buf && send_buf)
   {
      if(!IsSuspended())
	 cache->TreeChanged(this,"/");
      SetupTranslation();
   }
}

void Fish::ClassInit()
{
   // register the class
   Register("fish",Fish::New);
}
FileAccess *Fish::New() { return new Fish(); }

DirList *Fish::MakeDirList(ArgV *args)
{
   return new FishDirList(this,args);
}
#include "FileGlob.h"
Glob *Fish::MakeGlob(const char *pattern)
{
   return new GenericGlob(this,pattern);
}
ListInfo *Fish::MakeListInfo(const char *p)
{
   return new FishListInfo(this,p);
}

#undef super
#define super DirList
#include "ArgV.h"

int FishDirList::Do()
{
   if(done)
      return STALL;

   if(buf->Eof())
   {
      done=true;
      return MOVED;
   }

   if(!ubuf)
   {
      const char *cache_buffer=0;
      int cache_buffer_size=0;
      int err;
      if(use_cache && FileAccess::cache->Find(session,pattern,FA::LONG_LIST,&err,
				    &cache_buffer,&cache_buffer_size))
      {
	 if(err)
	 {
	    SetErrorCached(cache_buffer);
	    return MOVED;
	 }
	 ubuf=new IOBuffer(IOBuffer::GET);
	 ubuf->Put(cache_buffer,cache_buffer_size);
	 ubuf->PutEOF();
      }
      else
      {
	 session->Open(pattern,FA::LONG_LIST);
	 session.Cast<Fish>()->DontEncodeFile();
	 ubuf=new IOBufferFileAccess(session);
	 if(FileAccess::cache->IsEnabled(session->GetHostName()))
	    ubuf->Save(FileAccess::cache->SizeLimit());
      }
   }

   const char *b;
   int len;
   ubuf->Get(&b,&len);
   if(b==0) // eof
   {
      buf->PutEOF();
      FileAccess::cache->Add(session,pattern,FA::LONG_LIST,FA::OK,ubuf);
      return MOVED;
   }

   int m=STALL;

   if(len>0)
   {
      buf->Put(b,len);
      ubuf->Skip(len);
      m=MOVED;
   }

   if(ubuf->Error())
   {
      SetError(ubuf->ErrorText());
      m=MOVED;
   }
   return m;
}

const char *FishDirList::Status()
{
   if(ubuf && !ubuf->Eof() && session->IsOpen())
   {
      return xstring::format(_("Getting file list (%lld) [%s]"),
		     (long long)session->GetPos(),session->CurrentStatus());
   }
   return "";
}

void FishDirList::SuspendInternal()
{
   super::SuspendInternal();
   if(ubuf)
      ubuf->SuspendSlave();
}
void FishDirList::ResumeInternal()
{
   if(ubuf)
      ubuf->ResumeSlave();
   super::ResumeInternal();
}

static FileSet *ls_to_FileSet(const char *b,int len)
{
   FileSet *set=new FileSet;
   while(len>0) {
      // find one line
      const char *line=b;
      int ll=len;
      const char *eol=find_char(b,len,'\n');
      if(eol) {
	 ll=eol-b;
	 len-=ll+1;
	 b+=ll+1;
      } else {
	 len=0;
      }
      if(ll && line[ll-1]=='\r')
	 --ll;
      if(ll==0)
	 continue;

      FileInfo *f=FileInfo::parse_ls_line(line,ll,"GMT");
      if(!f)
	 f=FileInfo::parse_ls_special(line,ll,"GMT");

      if(!f)
	 continue;

      set->AddListed(f);
   }
   // Remote shell output must not introduce path components into file names.
   set->ExcludeCompound();
   return set;
}

FileSet *Fish::ParseLongList(const char *b,int len,int *err) const
{
   if(err)
      *err=0;
   return ls_to_FileSet(b,len);
}

// FishListInfo implementation
FileSet *FishListInfo::Parse(const char *b,int len)
{
   return ls_to_FileSet(b,len);
}


#include "modconfig.h"
#ifdef MODULE_PROTO_FISH
void module_init()
{
   Fish::ClassInit();
}
#endif
