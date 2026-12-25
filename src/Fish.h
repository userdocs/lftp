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

#ifndef FISH_H
#define FISH_H

#include "SSH_Access.h"
#include "StringSet.h"

class Fish : public SSH_Access
{
   enum state_t
   {
      DISCONNECTED,
      CONNECTING,
      CONNECTING_1,
      CONNECTED,
      FILE_RECV,
      FILE_SEND,
      WAITING,
      DONE
   };

   state_t state;

   void Init();

   int max_send;
   void	 Send(const char *format,...) PRINTF_LIKE(2,3);
   void	 SendMethod();
   void	 SendArrayInfoRequests();
   void	 SendRetrieve(const char *e);
   void	 SendContinuedStore(const char *e);

   void DisconnectLL();
   void HandleTimeout();
   int IsConnected() const
      {
	 if(state==DISCONNECTED)
	    return 0;
	 if(state==CONNECTING)
	    return 1;
	 return 2;
      }

   off_t body_size;
   off_t bytes_received;

   enum expect_t
   {
      EXPECT_FISH,
      EXPECT_VER,
      EXPECT_PWD,
      EXPECT_CWD,
      EXPECT_DIR,
      EXPECT_RETR_INFO,
      EXPECT_RETR,
      EXPECT_INFO,
      EXPECT_DEFAULT,
      EXPECT_STOR_PRELIMINARY,
      EXPECT_STOR,
      EXPECT_QUOTE,
      EXPECT_IGNORE
   };

   void PushExpect(expect_t);
   int HandleReplies();
   void CloseExpectQueue();
   int ReplyLogPriority(int);

   xqueue<expect_t,xarray<expect_t> > RespQueue;
   StringSet path_queue;
   void  PushDirectory(const char *d) { path_queue.Append(d); }
   void  PopDirectory(xstring *d) { d->set_allocated(path_queue.Pop()); }
   void	 EmptyPathQueue() { path_queue.Empty(); }

   bool  RespQueueIsEmpty() { return RespQueue.count()==0; }
   int	 RespQueueSize() { return RespQueue.count(); }
   void  EmptyRespQueue() { RespQueue.empty(); }

   void GetBetterConnection(int level);
   void MoveConnectionHere(Fish *o);

   xstring line;
   enum { MAX_MESSAGE_LENGTH=0x100000 };
   xstring message;

   // What ends a listing, a download or the output of "quote" whose reply is in
   // RespQueue, when it has a token of its own (see UsesEndMarker); null
   // otherwise. It belongs to the connection, like RespQueue.
   xstring end_marker;
   bool list_at_bol;	// the listing data handed out so far ends a line
   xstring list_tail;	// the last bytes of the listing data handed out
   listing_cut_t listing_cut;
   void ListingCutShort(const char *said);
   void KeepListTail(const char *b,int len);

   // The data of a marked reply has been handed out; its last lines are read.
   bool data_ended;
   bool data_failed;	// the server's command said that it failed
   bool data_partial;	// the download does not ask for the whole file
   bool timed_out;	// the disconnect under way is a timeout
   bool data_given;	// data of the reply was taken since Open()
   off_t reply_size;	// the size of the file in the reply to this download
   off_t known_size;	// the largest one told before it was sent, since Open()
   bool HeldPlainEnd() const;
   void CheckDownloadEnd();
   bool ShorterThanBefore();
   // fish:charset when it is not lftp's own charset, else 0.
   const char *SendCharset() const;
   // Sets the translation of send_buf and recv_recoder to it.
   void SetupTranslation();
   // recv_buf holds what the server sends as it is: the size of a file counts
   // those bytes. Lines of replies, listings and the output of "quote" are
   // decoded as they are taken from it; the data of a file is not.
#ifdef HAVE_ICONV
   Ref<DataRecoder> recv_recoder;
#endif
   Buffer decoded;	// listing or output, not yet handed out
   bool Decodes() const;	// what Read() hands out now
   void DecodeData(const char *b,int len);
   bool FinishDecoding();
   void DecodeLine(xstring &s);
   void DropDecoded();
   // Makes `out` the word which names `name` in a command. It is written in
   // lftp's charset: send_buf translates the whole command. False, with `out` a
   // word that names nothing, when fish:charset cannot hold the name. `ls_arg`
   // is for an argument of the user's "ls", where "-l" is an option.
   bool EncodeName(const char *name,xstring &out,bool ls_arg=false) const;
   // The same for `file` as FishDirList makes it of the arguments of "ls".
   bool EncodeListArgs(const char *args,xstring &out) const;
   // True, with the error set, when the open operation is on such a name.
   bool RefuseUnheldNames();
   void SendList(const char *ls,const char *e);
   void SendTargetCommand(const char *name,const char *command,const char *e,const char *e1);
   void MakeEndMarker();
   int MarkedDataSize(const char *b,int len,bool *full) const;
   // A reply with a marker is whole only when that marker has arrived.
   bool UsesEndMarker() const;

   bool	 eof;
   bool	 encode_file;

public:
   static void ClassInit();

   Fish();
   Fish(const Fish*);
   ~Fish();

   const char *GetProto() const { return "fish"; }
   const char *ListedName(const char *name,xstring &buf) const;

   FileAccess *Clone() const { return new Fish(this); }
   static FileAccess *New();

   int Do();
   int Done();
   int Read(Buffer *,int);
   int Write(const void *,int);
   int StoreStatus();
   int Buffered();

   void Close();
   const char *CurrentStatus();
   listing_cut_t ListingCut() const { return listing_cut; }

   void Reconfig(const char *name=0);

   bool SameSiteAs(const FileAccess *fa) const;
   bool SameLocationAs(const FileAccess *fa) const;

   DirList *MakeDirList(ArgV *args);
   Glob *MakeGlob(const char *pattern);
   ListInfo *MakeListInfo(const char *p);
   FileSet *ParseLongList(const char *buf,int len,int *err=0) const;

   void DontEncodeFile() { encode_file=false; }

   bool NeedSizeDateBeforehand() { return true; }

   void SuspendInternal();
   void ResumeInternal();
};

class FishDirList : public DirList
{
   SMTaskRef<IOBuffer> ubuf;
   const xstring_ca pattern;

public:
   FishDirList(Fish *s,ArgV *a)
      : DirList(s,a), pattern(args->CombineShellQuoted(1)) {}
   const char *Status();
   int Do();

   void SuspendInternal();
   void ResumeInternal();
};

class FishListInfo : public GenericParseListInfo
{
   FileSet *Parse(const char *buf,int len);
public:
   FishListInfo(Fish *session,const char *path)
      : GenericParseListInfo(session,path)
      {
	 can_get_prec_time=false;
      }
};

#endif
