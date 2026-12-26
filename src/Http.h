/*
 * lftp - file transfer program
 *
 * Copyright (c) 1996-2016 by Alexander V. Lukyanov (lav@yars.free.net)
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

#ifndef HTTP_H
#define HTTP_H

#include "NetAccess.h"
#include "buffer.h"
#include "lftp_ssl.h"
#include "HttpHeader.h"
#include "HttpAuth.h"

class Http : public NetAccess
{
   enum state_t
   {
      DISCONNECTED,
      CONNECTING,
      CONNECTED,
      RECEIVING_HEADER,
      RECEIVING_BODY,
      DONE
   };

   enum tunnel_state_t {
      NO_TUNNEL,
      TUNNEL_WAITING,
      TUNNEL_ESTABLISHED
   };

   state_t state;
   tunnel_state_t tunnel_state;

   void Init();

   void Send(const xstring& str);
   void	Send(const char *format,...) PRINTF_LIKE(2,3);
   void Send(const HttpHeader *hdr);

   class Connection
   {
      xstring_c closure;
   public:
      int sock;
      SMTaskRef<IOBuffer> send_buf;
      SMTaskRef<IOBuffer> recv_buf;
      void MakeBuffers();
#if USE_SSL
      Ref<lftp_ssl> ssl;
      void MakeSSLBuffers();
#endif

      void SuspendInternal()
      {
	 if(send_buf) send_buf->SuspendSlave();
	 if(recv_buf) recv_buf->SuspendSlave();
      }
      void ResumeInternal()
      {
	 if(send_buf) send_buf->ResumeSlave();
	 if(recv_buf) recv_buf->ResumeSlave();
      }

      Connection(int s,const char *c);
      ~Connection();
   };

   Ref<Connection> conn;

   static void AppendHostEncoded(xstring&,const char *);
   void SendMethod(const char *,const char *);
   const char *last_method;
   xstring_c last_uri;
   xstring_c last_url; // for proxy requests

   enum { HTTP_NONE=0, HTTP_POST, HTTP_MOVE, HTTP_COPY, HTTP_PROPFIND } special;
   xstring special_data;

   void DirFile(xstring& path,const xstring& ecwd,const xstring& efile) const;
   void SendAuth();
   void SendProxyAuth();
   void SendCacheControl();
   void SendBasicAuth(const char *tag,const char *auth);
   void SendBasicAuth(const char *tag,const char *u,const char *p);
   void SendRequest(const char *connection,const char *f);
   void SendRequest(const char *connection=0)
      {
	 SendRequest(connection,file);
      }
   int SendArrayInfoRequest(); // returns count of sent requests
   void ProceedArrayInfo();
   FileInfo *NextFileForInfo();
   void SendPropfind(const xstring& efile,int depth);
   void SendPropfindBody();
   static const xstring& FormatLastModified(time_t);
   void SendProppatch(const xstring& efile);

   int status_code;
   void HandleHeaderLine(const char *name,const char *value);
   static const xstring& extract_quoted_header_value(const char *value,const char **end=0);
   void HandleRedirection();
   void GetBetterConnection(int level);
   void SetCookie(const char *val);
   void MakeCookie(xstring &cookie,const char *host,const char *path);
   void CookieMerge(xstring &c,const char *add);
   bool CookieClosureMatch(const char *closure,const char *host,const char *path);

   void DisconnectLL();
   void ResetRequestData();
   void MoveConnectionHere(Http *o);
   int IsConnected() const
      {
	 if(!conn)
	    return 0;
	 if(state==CONNECTING || tunnel_state==TUNNEL_WAITING)
	    return 1;
	 return 2;
      }
   void LogErrorText();

   xstring status;
   int status_consumed;
   int proto_version;
   xstring line;
   off_t body_size;
   off_t bytes_received;
   bool sent_eot;

   bool ModeSupported();
   bool ModeIs(open_mode m) const {
      if(m==STORE)
	 return mode==m && !sending_proppatch;
      return mode==m;
   }

   int  keep_alive_max;
   bool keep_alive;

   int array_send;

   bool chunked;
   bool chunked_trailer;
   off_t chunk_size;
   off_t chunk_pos;
   int header_size;	 // bytes of the header lines of the reply so far

   void RefuseReply(const char *why);

   off_t request_pos;

   Ref<DirectedBuffer> inflate;
   SMTaskRef<IOBuffer> propfind;
   xstring_c content_encoding;
   static bool IsCompressed(const char *s);
   bool CompressedContentEncoding() const;
   bool CompressedContentType() const;

   bool no_ranges;
   bool seen_ranges_bytes;
   // No Range is asked for this file again: its body is decoded, so a place in
   // it is none of what a Range counts. The whole file comes and what is there
   // already is skipped.
   bool whole_file;
   // What a Content-Range in bytes said of the body; range_first<0: none did.
   // range_total is NO_SIZE when the server does not tell it.
   off_t range_first,range_last,range_total;
   off_t range_asked;	   // where the Range header of the request began; <0: none
   const char *RangeError() const;
   // A 206 may hold less than was asked for. Where its body ends before the
   // file does, the rest is asked for from the position which has been reached.
   off_t part_from;	   // `pos` when the file was asked for
   off_t part_total;	   // the size told by a part which ended early; <0: none did
   off_t part_reached;	   // the furthest end of a part of this file; <0: none
   int part_stalls;	   // parts which ended no further on than asked from or reached
   bool PartEndsEarly() const;
   void AskForRest();
   int EndOfBody();
   off_t length_told;	   // the Content-Length of this reply; <0: none
   bool DecodesBody() const;
   bool StreamCutShort() const;
   void RefuseCutStream();
   // Compressed bodies of this file which ended too early with the connection.
   // (A query about several files counts for each of them.)
   off_t cut_at;	   // where the last one ended; <0: none did
   int cut_streams;
   bool entity_date_set;
   bool sending_proppatch;

   bool no_cache;
   bool no_cache_this;

   // for WWW[0] and PROXY[1]
   int  auth_sent[2];
   HttpAuth::scheme_t auth_scheme[2];
   void NewAuth(const char *hdr,HttpAuth::target_t target,const char *user,const char *pass);
   void SendAuth(HttpAuth::target_t target,const char *user,const char *uri);

   xstring_c auth_user;
   xstring_c auth_pass;

   bool use_propfind_now;
   xstring allprop;

   // REMOVE and REMOVE_DIR: a server deletes a collection with everything below
   // it (RFC 4918, 9.6.1), also for a request which asks it not to. So a PROPFIND
   // asks first: REMOVE_DIR whether the collection is empty, REMOVE whether the
   // name is none. REMOVE asks with HEAD, too, where there is no PROPFIND.
   enum remove_step_t { ASK_PROPFIND, ASK_HEAD, SEND_DELETE };
   remove_step_t remove_step;  // the next request
   Time remove_asked;	       // when the last question was sent
   Time remove_answered;       // when the answer to it was taken
   bool webdav_seen;	       // a header which only a WebDAV server sends
   // Two ages bound what an answer lets go. It is taken only within
   // REMOVE_QUESTION_SECONDS of its question: a suspended session reads a waiting
   // answer late. And the next request is made only within REMOVE_ANSWER_SECONDS
   // of that: the session may be suspended in between, or the connection slow to
   // make. Otherwise the question is asked again, REMOVE_LATE_ANSWERS-1 times in
   // one removal.
   enum { REMOVE_QUESTION_SECONDS=30, REMOVE_ANSWER_SECONDS=5, REMOVE_LATE_ANSWERS=3 };
   int late_answers;	       // answers of this removal which were too old
   bool delete_sent;	       // a DELETE of this removal may have been carried out
   bool found_absent;	       // and then the name was not there: see NoFileMeansAbsent()
   // True while the reply awaited is one to a question before a DELETE.
   bool Asking() const {
      return (mode==REMOVE || mode==REMOVE_DIR) && last_method
	 && strcmp(last_method,"DELETE");
   }
   const char *Untold() const;
   bool CanAskAgain() const;
   bool RequestNamesDirectory() const;
   bool RedirectsToDirectory() const;
   void RefuseRemove(const char *why);
   void ProceedRemove(remove_step_t next);
   bool MayAskLateAgain();
   void HandleQuestionStatus();

   long retry_after;

   const char *user_agent;

   int _Read(Buffer *,int);  // does not update pos, rate_limit, retries, does not check state.
   void _Skip(int to_skip); // skip in recv_buf or inflate (unless moved), update real_pos
   void _UpdatePos(int to_skip); // update real_pos, chunk_pos etc.

protected:
   bool hftp;  // ftp over http proxy.
   bool https; // secure http
   bool use_head;

public:
   static void ClassInit();

   Http();
   Http(const Http *);
   ~Http();

   const char *GetProto() const { return "http"; }
   bool NoFileMeansAbsent() const { return found_absent; }

   FileAccess *Clone() const { return new Http(this); }
   static FileAccess *New();
   FileSet *ParseLongList(const char *buf,int len,int *err=0) const;

   int Do();
   int Done();
   int Read(Buffer *,int);
   int Write(const void *,int);
   int StoreStatus();
   int SendEOT();
   int Buffered();

   void	ResetLocationData();

   void Close();
   const char *CurrentStatus();

   void Reconfig(const char *name=0);

   bool SameSiteAs(const FileAccess *fa) const;
   bool SameLocationAs(const FileAccess *fa) const;
   void ForgetCredentials();

   DirList *MakeDirList(ArgV *a);
   Glob *MakeGlob(const char *pattern);
   ListInfo *MakeListInfo(const char *path);

   void UseCache(bool use) { no_cache_this=!use; }

   bool NeedSizeDateBeforehand() { return true; }

   void SuspendInternal();
   void ResumeInternal();

   static const time_t ATOTM_ERROR = -1;
   static time_t atotm (const char *time_string);
   static bool IsDate(time_t t);  // of the years 1 to 9999
};

class HFtp : public Http
{
public:
   HFtp();
   HFtp(const HFtp *);
   ~HFtp();

   const char *GetProto() const { return "hftp"; }

   FileAccess *Clone() const { return new HFtp(this); }
   static FileAccess *New();

   virtual void Login(const char *,const char *);
   virtual void Reconfig(const char *);
};

class Https : public Http
{
public:
   Https();
   Https(const Https *);
   ~Https();

   const char *GetProto() const { return "https"; }

   FileAccess *Clone() const { return new Https(this); }
   static FileAccess *New();
};

#endif//HTTP_H
