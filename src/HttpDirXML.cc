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

#include <config.h>
#include "HttpDir.h"
#include "log.h"
#include "url.h"
#include "misc.h"

#if USE_EXPAT
#include <expat.h>

struct xml_context
{
   xarray_s<xstring_c> stack;
   Ref<FileSet> fs;
   Ref<FileInfo> fi;
   xstring base_dir;
   xstring chardata;

   // What a listing does not need, for the question whether a directory is
   // empty: there every response counts, also one which gives no entry.
   bool multistatus;	    // the root element is DAV:multistatus
   int self_count;	    // responses which name base_dir
   int other_count;	    // responses which name something else
   int unreadable_count;    // responses which do not tell what they are about
   bool self_is_collection;
   int href_count;	    // of the current response
   bool has_name;	    // the current response: its href is not empty
   bool named_self;	    // the current response
   bool is_collection;
   bool failed_status;
   int responses;	    // open DAV:response elements
   bool split_name;	    // the current response: an element inside its href
   bool unnamed_self;	    // the current response: the root, without a path

   // For the question whether base_dir is a collection: of the responses which
   // name it, of the current response and of the current propstat.
   bool self_names_collection;	// DAV:collection, anywhere in one of them
   bool self_type_told;		// a resourcetype of status 200
   bool self_type_doubted;	// a resourcetype of another status, or of none
   bool self_has_slash;		// its href ends in "/"
   bool names_collection;
   bool type_told;
   bool type_doubted;
   bool has_slash;
   bool has_type;
   int propstat_status;		// 1: 200, -1: another, 0: none

   xml_context()
      : multistatus(false), self_count(0), other_count(0), unreadable_count(0),
	self_is_collection(false), href_count(0), has_name(false), named_self(false),
	is_collection(false), failed_status(false), responses(0), split_name(false),
	unnamed_self(false), self_names_collection(false),
	self_type_told(false), self_type_doubted(false), self_has_slash(false),
	names_collection(false), type_told(false), type_doubted(false),
	has_slash(false), has_type(false), propstat_status(0) {}

   void count_response();
   void leave_out();
   bool root_listed() const {
      return base_dir.length()==0 || base_dir.eq("~");
   }
   void push(const char *);
   void pop();
   void process_chardata();

   bool inside(const char *tag) const {	// an element above the current one
      for(int i=1; i<stack.count(); i++)
	 if(top(i).eq(tag))
	    return true;
      return false;
   }

   void set_base_dir(const char *d) {
      // the same form as process_chardata gives an href, so that the directory
      // itself is recognized ("" for the root, "~name" for "/~name")
      base_dir.set(d);
      base_dir.chomp('/');
      if(base_dir.begins_with("/~"))
	 base_dir.set_substr(0,1,"",0);
   }
   const xstring_c& top(int i=0) const {
      return stack.count()>i ? stack[stack.count()-i-1] : xstring_c::null;
   }

   bool in(const char *tag) const {
      return top().eq(tag);
   }
   bool in(const char *tag0,const char *tag1) const {
      return top(0).eq(tag0) && top(1).eq(tag1);
   }
   bool has_chardata() const {
      return chardata.length()>0;
   }

   void log_tag(const char *end="") const {
      const char *tag=top();
      Log::global->Format(10,"XML: %*s<%s%s>\n",stack.length()*2,"",end,tag);
   }
   void log_tag_end() const { log_tag("/"); }
   void log_data() const {
      Log::global->Format(10,"XML: %*s`%s'\n",stack.length()*2+2,"",chardata.get());
   }
};

// An entry of the document is missing from the result: nothing is to be
// deleted on the strength of it.
void xml_context::leave_out()
{
   if(!fs)
      fs=new FileSet;
   fs->SetRejectedLines();
}

void xml_context::push(const char *s)
{
   stack.append(s);
   log_tag();

   // An element inside a name: only parts of the name could be read.
   if(top(1).eq("DAV:href") && top(2).eq("DAV:response"))
      split_name=true;

   if(stack.count()==1)
      multistatus=in("DAV:multistatus");
   if(in("DAV:response"))
      responses++;
   // A response inside a response is about no entry: nothing in it is read,
   // and the document cannot be told apart.
   if(responses>1)
   {
      if(in("DAV:response"))
      {
	 unreadable_count++;
	 leave_out();
      }
      chardata.truncate();
      return;
   }
   // A status holds text only. With elements in it, it cannot be read.
   if(top(1).eq("DAV:status"))
   {
      if(top(2).eq("DAV:propstat"))
	 propstat_status=-1;
      else
	 failed_status=true;
   }
   if(in("DAV:response"))
   {
      fi=new FileInfo;	// an entry which got no name is deleted here
      href_count=0;
      has_name=named_self=is_collection=failed_status=false;
      names_collection=type_told=type_doubted=has_slash=false;
      split_name=unnamed_self=false;
      if(stack.count()!=2)
	 unreadable_count++;
   }
   else if(in("DAV:href","DAV:response"))
   {
      href_count++;
      if(fi && fi->name)   // the entry of the first name is lost
	 leave_out();
   }
   else if(in("DAV:propstat","DAV:response"))
   {
      has_type=false;
      propstat_status=0;
   }
   else if(in("DAV:resourcetype"))
   {
      if(top(1).eq("DAV:prop") && top(2).eq("DAV:propstat"))
	 has_type=true;
      else
	 type_doubted=true;
   }
   else if(in("DAV:collection") && fi)	// none outside of a response
   {
      fi->SetType(fi->DIRECTORY);
      fi->SetMode(0755);
      names_collection=true;
      if(in("DAV:collection","DAV:resourcetype"))
	 is_collection=true;
   }
   // Of a resourcetype only DAV:collection is understood: anything else in it
   // may be a collection written another way.
   if(fi && !in("DAV:collection") && inside("DAV:resourcetype"))
      type_doubted=true;
   chardata.truncate();
}

// A response with several names, or one which says that it failed, does not
// tell whether it stands for base_dir itself or for something in it.
void xml_context::count_response()
{
   if(href_count!=1 || !has_name || failed_status)
      unreadable_count++;
   else if(!named_self)
      other_count++;
   else
   {
      self_count++;
      self_is_collection=is_collection;
      self_names_collection|=names_collection;
      self_type_told|=type_told;
      self_type_doubted|=type_doubted;
      self_has_slash|=has_slash;
   }
}

void xml_context::pop()
{
   if(responses>1)
   {
      if(in("DAV:response"))
	 responses--;
      chardata.truncate();
      stack.chop();
      return;
   }
   if(has_chardata())
      process_chardata();
   chardata.truncate();   // it is of this element, not of the one around it
   if(in("DAV:propstat","DAV:response") && has_type)
   {
      if(propstat_status>0)
	 type_told=true;
      else
	 type_doubted=true;
   }
   if(in("DAV:response"))
   {
      responses--;
      count_response();
      if(fi && fi->name.length()>0 && !split_name)
      {
	 if(!fs)
	    fs=new FileSet;
	 fs->AddListed(fi.borrow());
      }
      else if(!unnamed_self)
	 leave_out();
      fi=0;	 // what follows belongs to no entry
   }
   log_tag_end();
   stack.chop();
}

void xml_context::process_chardata()
{
   log_data();
   if(in("DAV:resourcetype"))
   {
      if(strspn(chardata," \t\r\n")<chardata.length())
	 type_doubted=true;
   }
   else if(in("DAV:status","DAV:response"))
   {
      int status=0;
      if(sscanf(chardata,"HTTP/%*s %d",&status)!=1 || status/100!=2)
	 failed_status=true;
   }
   else if(in("DAV:status","DAV:propstat"))
   {
      int status=0;
      const bool ok=(sscanf(chardata,"HTTP/%*s %d",&status)==1 && status==200);
      propstat_status=(ok && propstat_status>=0) ? 1 : -1;
   }
   else if(!fi)
   {
      // No response is open, so there is no entry to write to.
      return;
   }
   else if(in("DAV:href","DAV:response"))
   {
      if(split_name)
	 return;
      ParsedURL u(chardata,true,true,false);
      xstring& s=u.path;
      // no path: "scheme://host" or "ftp://host/c:/x"
      if(!s)
      {
	 // "scheme://host" and nothing more is the root
	 if(root_listed() && !chardata[url::path_index(chardata)])
	    unnamed_self=true;
	 return;
      }
      bool is_directory=false;
      if(s.last_char()=='/')
      {
	 is_directory=true;
	 s.chomp('/');
	 fi->SetType(fi->DIRECTORY);
	 fi->SetMode(0755);
      }
      else
      {
	 fi->SetType(fi->NORMAL);
	 fi->SetMode(0644);
      }
      if(s.begins_with("/~"))
	 s.set_substr(0,1,"",0);
      has_name=true;
      has_slash=is_directory;
      // the whole path: a child can have the name of its parent
      named_self=(s && base_dir.eq(s));
      const bool self=is_directory
	 && (base_dir.eq(s) || (s.length()==0 && root_listed()));
      fi->SetName(self ? "." : basename_ptr(s));
   }
   else if(in("DAV:getcontentlength"))
   {
      long long size_ll=0;
      if(sscanf(chardata,"%lld",&size_ll)==1 && size_ll>=0)
	 fi->SetSize(size_ll);
   }
   else if(in("DAV:getlastmodified"))
   {
      time_t tm=Http::atotm(chardata);
      if(tm!=Http::ATOTM_ERROR)
	 fi->SetDate(tm,0);
   }
   else if(in("DAV:creator-displayname"))
   {
      fi->SetUser(chardata);
   }
   else if(in("http://apache.org/dav/props/executable"))
   {
      if(chardata[0]=='T')
	 fi->SetMode(0755);
      else if(chardata[0]=='F')
	 fi->SetMode(0644);
   }
}

static void start_handle(void *data, const char *el, const char **attr)
{
   xml_context *ctx=(xml_context*)data;
   ctx->push(el);
}
static void end_handle(void *data, const char *el)
{
   xml_context *ctx=(xml_context*)data;
   ctx->pop();
}
static void chardata_handle(void *data, const char *chardata, int len)
{
   xml_context *ctx=(xml_context*)data;
   if(!ctx->fi)
      return;
   ctx->chardata.append(chardata,len);
}

FileSet *HttpListInfo::ParseProps(const char *b,int len,const char *base_dir)
{
   XML_Parser p = XML_ParserCreateNS(0,0);
   if(!p)
      return 0;
   xml_context ctx;
   ctx.set_base_dir(base_dir);
   XML_SetUserData(p,&ctx);
   XML_SetElementHandler(p, start_handle, end_handle);
   XML_SetCharacterDataHandler(p, chardata_handle);

   if(!XML_Parse(p, b, len, /*eof*/1))
   {
      Log::global->Format(0, "XML Parse error at line %d: %s\n",
	      (int)XML_GetCurrentLineNumber(p),
	      XML_ErrorString(XML_GetErrorCode(p)));
      XML_ParserFree(p);
      return 0;
   }
   XML_ParserFree(p);
   return ctx.fs.borrow();
}

// Reads the reply to a PROPFIND for request_path, the decoded path of the
// request. False unless it is a complete multi-status document, every response
// of which can be told apart and one of which names that path. A server or a
// proxy often writes another scheme and host into an href, so only the paths are
// compared; the request goes where it was sent anyway.
static bool read_answer(const char *b,int len,const char *request_path,xml_context &ctx)
{
   XML_Parser p = XML_ParserCreateNS(0,0);
   if(!p)
      return false;
   xstring dir(request_path);
   dir.rtrim('/');
   ctx.set_base_dir(dir);
   XML_SetUserData(p,&ctx);
   XML_SetElementHandler(p, start_handle, end_handle);
   XML_SetCharacterDataHandler(p, chardata_handle);

   const bool parsed=XML_Parse(p, b, len, /*eof*/1);
   if(!parsed)
      Log::global->Format(0, "XML Parse error at line %d: %s\n",
	      (int)XML_GetCurrentLineNumber(p),
	      XML_ErrorString(XML_GetErrorCode(p)));
   XML_ParserFree(p);

   return parsed && ctx.multistatus && ctx.unreadable_count==0 && ctx.self_count>0;
}

// Depth: 1. Only a document which names that collection and nothing else says
// that it is empty.
HttpListInfo::emptiness_t HttpListInfo::ParseEmptiness(const char *b,int len,const char *request_path)
{
   xml_context ctx;
   if(!read_answer(b,len,request_path,ctx))
      return EMPTINESS_UNKNOWN;
   if(ctx.other_count>0 || ctx.self_count>1)
      return DIR_NOT_EMPTY;
   // the answer for a file can look like that of an empty directory
   return ctx.self_is_collection ? DIR_EMPTY : EMPTINESS_UNKNOWN;
}

// Depth: 0. "No collection" needs one response, about the name asked for, whose
// resourcetype was reported and names none.
HttpListInfo::kind_t HttpListInfo::ParseKind(const char *b,int len,const char *request_path)
{
   xml_context ctx;
   if(!read_answer(b,len,request_path,ctx))
      return KIND_UNKNOWN;
   if(ctx.self_names_collection)
      return COLLECTION;
   if(ctx.other_count>0 || ctx.self_count>1
   || !ctx.self_type_told || ctx.self_type_doubted)
      return KIND_UNKNOWN;
   // "name/" for "name" is a directory, whatever the type says
   const int asked=strlen(request_path);
   if(ctx.self_has_slash && !(asked>0 && request_path[asked-1]=='/'))
      return KIND_UNKNOWN;
   return NO_COLLECTION;
}

void HttpDirList::ParsePropsFormat(const char *b,int len,bool eof)
{
   if(len==0)
      goto end;
   if(!xml_p)
   {
      xml_p=XML_ParserCreateNS(0,0);
      xml_ctx=new xml_context;
      xml_ctx->set_base_dir(curr_url->path);
      XML_SetUserData(xml_p,xml_ctx);
      XML_SetElementHandler(xml_p, start_handle, end_handle);
      XML_SetCharacterDataHandler(xml_p, chardata_handle);
   }
   if(!XML_Parse(xml_p, b, len, eof))
   {
      Log::global->Format(0, "XML Parse error at line %d: %s\n",
	      (int)XML_GetCurrentLineNumber(xml_p),
	      XML_ErrorString(XML_GetErrorCode(xml_p)));
      parse_as_html=true;
      return;
   }
   if(!xml_ctx->fs)
      goto end;
   xml_ctx->fs->rewind();
   for(;;)
   {
      FileInfo *info=xml_ctx->fs->curr();
      if(!info)
	 break;
      info->MakeLongName();
      buf->Put(info->longname);
      if(ls_options.append_type)
      {
	 if(info->filetype==info->DIRECTORY)
	    buf->Put("/");
	 else if(info->filetype==info->SYMLINK && !info->symlink)
	    buf->Put("@");
      }
      buf->Put("\n");
      xml_ctx->fs->next();
   }
   xml_ctx->fs->Empty();
end:
   if(eof && xml_p)
   {
      XML_ParserFree(xml_p);
      xml_p=0;
      delete xml_ctx;
      xml_ctx=0;
   }
}
#else // !USE_EXPAT
FileSet *HttpListInfo::ParseProps(const char *b,int len,const char *base_dir) { return 0; }
HttpListInfo::emptiness_t HttpListInfo::ParseEmptiness(const char *b,int len,const char *request_path)
{
   return EMPTINESS_UNKNOWN;   // no XML parser to read the answer with
}
HttpListInfo::kind_t HttpListInfo::ParseKind(const char *b,int len,const char *request_path)
{
   return KIND_UNKNOWN;
}
void HttpDirList::ParsePropsFormat(const char *b,int len,bool eof) {}
#endif // !USE_EXPAT
