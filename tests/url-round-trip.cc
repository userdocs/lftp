/*
 * lftp - file transfer program
 *
 * Copyright (c) 2026 by lftp contributors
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

// lftp writes URLs (of wildcard matches, targets and script lines) and reads
// them again. The path must survive that: a "~" which is part of a name must not
// come back as a home directory, and a home directory must stay one.

#include <config.h>
#include <stdio.h>
#include <string.h>
#include "url.h"
#include "misc.h"
#include "xstring.h"
#include "private-home.h"

char *program_name;

static int failures;

// The path which a URL names, in one spelling: without "./", and "~" for no path.
static const char *normal(const char *path)
{
   static xstring buf;
   buf.set("");
   if(!path || !*path)
      path="~";
   for(const char *p=path; *p; p++) {
      if(p[0]=='.' && p[1]=='/' && (p==path || p[-1]=='/')) {
	 p++;
	 continue;
      }
      buf.append(*p);
   }
   return buf;
}

static bool is_ftp_like(const char *proto)
{
   return !strncmp(proto,"ftp",3) || !strcmp(proto,"hftp");
}

static bool is_http(const char *proto)
{
   return !strcmp(proto,"http") || !strcmp(proto,"https");
}

static void expect_path(const char *what,const char *url,const char *proto,const char *want)
{
   ParsedURL u(url,true);
   // to a web server the home directory is the root, and "/~" is a name
   if(is_http(proto) && want[0]=='~' && (want[1]==0 || want[1]=='/'))
      want=want[1] ? want+1 : "/";
   xstring_c wanted(normal(want));
   const char *got=normal(u.path);
   // "/~x" is "~x" there: only the name "~" itself is apart
   if(is_http(proto) && wanted[0]=='/' && wanted[1]=='~' && wanted[2] && wanted[2]!='/'
   && !strcmp(got,wanted+1))
      u.path.set(wanted), got=wanted;
   if(u.proto && !strcmp(u.proto,proto) && !strcmp(got,wanted))
      return;
   printf("FAIL %s: '%s' is read as '%s', not '%s'\n",what,url,got,wanted.get());
   failures++;
}

// url_file() adds a name to the URL of a directory; base_path is what that URL
// names. A name which starts with "~" is a home directory, unless it is written
// "./~x" as listings have it.
static void add_names(const char *proto,const char *base,const char *base_path)
{
   static const char *const names[]={"./~x","./~","./~bob/f","./f","~x","~","~bob/f",0};
   for(int i=0; names[i]; i++) {
      const char *name=names[i];
      xstring_c url(url_file(base,name));
      xstring want;
      if(name[0]=='~')
	 want.set(name);
      else
	 want.set(dir_file(base_path,name+2));
      xstring what;
      what.setf("url_file(%s, %s)",base,name);
      expect_path(what,url,proto,want);
   }
}

// What FileAccess::GetFileURL() does with a path of a session.
static void write_path(const char *proto,const char *path,const char *home,const char *want)
{
   ParsedURL u;
   u.proto.set(proto);
   u.host.set("h");
   u.path.set(path);
   xstring buf;
   u.CombineTo(buf,home);
   xstring what;
   what.setf("path %s (home %s) of %s",path,home?home:"unknown",proto);
   expect_path(what,buf,proto,want);
}

// The spelling matters to a web server's cookies and keys: "/~user" stays so.
static void spelled(const char *proto,const char *path,const char *want)
{
   ParsedURL u;
   u.proto.set(proto);
   u.host.set("h");
   u.path.set(path);
   xstring buf;
   u.CombineTo(buf);
   if(!strcmp(buf,want))
      return;
   printf("FAIL path %s of %s is written '%s', not '%s'\n",path,proto,buf.get(),want);
   failures++;
}

int main(int,char **argv)
{
   private_home(argv);
   program_name=argv[0];

   static const char *const protos[]={"ftp","ftps","hftp","fish","sftp","http","https",0};
   static const char *const paths[]={
      "/~x","/~","/~bob/f","/dir/~x","/dir/f","/",
      "~/~x","~/~","~/~bob/f","~/dir/~x","~/f",
      "~x","~bob/f",0};

   for(int p=0; protos[p]; p++) {
      const char *proto=protos[p];
      for(int i=0; paths[i]; i++)
	 write_path(proto,paths[i],0,paths[i]);
      write_path(proto,"~",0,"~");

      xstring root,login,below,base;
      // at the root
      root.setf(is_ftp_like(proto)?"%s://h/%%2F":"%s://h/",proto);
      add_names(proto,root,"/");
      // below it
      below.setf(is_ftp_like(proto)?"%s://h/%%2Fdir":"%s://h/dir",proto);
      add_names(proto,below,"/dir");
      if(is_http(proto)) {
	 // a directory "~", as it is typed or received
	 base.setf("%s://h/~/",proto);
	 add_names(proto,base,"/~");
	 base.setf("%s://h/%%7E",proto);
	 add_names(proto,base,"/~");
	 continue;
      }
      // at the login directory, as GetFileURL() writes it and as it is typed
      login.setf("%s://h",proto);
      add_names(proto,login,"~");
      login.setf(is_ftp_like(proto)?"%s://h/":"%s://h/~/",proto);
      add_names(proto,login,"~");
      base.setf(is_ftp_like(proto)?"%s://h/dir":"%s://h/~/dir",proto);
      add_names(proto,base,"~/dir");
   }

   static const char *const web[]={"http","https",0};
   for(int i=0; web[i]; i++) {
      xstring url;
      spelled(web[i],"/~user",url.setf("%s://h/~user",web[i]));
      spelled(web[i],"/~user/f",url.setf("%s://h/~user/f",web[i]));
      spelled(web[i],"/~",url.setf("%s://h/~",web[i]));
      spelled(web[i],"/~/f",url.setf("%s://h/~/f",web[i]));
      // the home directory is the root
      spelled(web[i],"~",url.setf("%s://h",web[i]));
      spelled(web[i],"~/f",url.setf("%s://h/f",web[i]));
   }
   spelled("fish","/~user","fish://h/%7Euser");
   spelled("sftp","/~user","sftp://h/%7Euser");

   // A server whose login directory is "/": "%2F" is not written then, and both
   // readings name the same.
   write_path("ftp","/~x","/","~/~x");
   write_path("hftp","/~x","/","~/~x");
   write_path("ftp","/dir/f","/","~/dir/f");

   // "file:" reads "~" literally.
   static const char *const file_paths[]={"/~x","/~","/~bob/f","/dir/~x","~x","~bob/f","~/~x","./~x",0};
   for(int i=0; file_paths[i]; i++)
      write_path("file",file_paths[i],0,file_paths[i]);
   add_names("file","file:/","/");
   add_names("file","file:/dir","/dir");

   return failures!=0;
}
