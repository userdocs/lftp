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

#include <config.h>
#include <string.h>
#include "api/FsPath.h"
#include "api/ApiText.h"
#include "StringSet.h"

namespace lftp_api {

static const size_t kMaxOperandBytes = 4096;

bool fs_name_is_operable(const char *name, bool local)
{
   if(!name || !*name)
      return false;
   if(!strcmp(name, ".") || !strcmp(name, ".."))
      return false;
   if(strchr(name, '/'))
      return false;
   if(!local && !api_text_is_safe(name, false))
      return false;
   return true;
}

void fs_join(const char *dir, const char *name, xstring &out)
{
   dir = api_nz(dir);
   name = api_nz(name);
   xstring r;
   if(!*dir) {
      if(*name == '~')
         r.set("./");
      r.append(name);
   } else {
      r.set(dir);
      if(!r.ends_with("/"))
         r.append('/');
      r.append(name);
   }
   out.set(r);
}

void fs_split(const char *path, xstring &parent, xstring &leaf)
{
   path = api_nz(path);
   size_t n = strlen(path);
   while(n > 1 && path[n - 1] == '/')
      n--;
   if(n == 1 && path[0] == '/') {
      parent.set("/");
      leaf.set("");
      return;
   }
   size_t i = n;
   while(i > 0 && path[i - 1] != '/')
      i--;
   size_t pn = i;
   while(pn > 1 && path[pn - 1] == '/')
      pn--;
   xstring p, l;
   p.nset(path, static_cast<int>(pn));
   l.nset(path + i, static_cast<int>(n - i));
   parent.set(p);
   leaf.set(l);
}

ApiStatus fs_check_operand(const char *path, bool local, const char *field)
{
   if(!path || !*path)
      return api_bad_arg("path is empty", field);
   if(strlen(path) > kMaxOperandBytes)
      return api_bad_arg("path is longer than 4096 bytes", field);
   if(api_looks_like_url(path))
      return api_bad_arg("a URL is not a path", field);
   if(!local && !api_text_is_safe(path, false))
      return api_unsafe_text(field);
   return ApiStatus::Ok();
}

namespace {

// Where a path points, as components below a base. The base is the file system
// root, or (tilde) the home directory when it is not known: then a "~user"
// first component stands for that user's home.
struct Location {
   bool tilde;
   StringSet comps;
   Location() : tilde(false) {}
};

void split_into(const char *p, StringSet &out)
{
   while(*p) {
      while(*p == '/')
         p++;
      if(!*p)
         break;
      const char *end = strchr(p, '/');
      size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
      if(!(len == 1 && p[0] == '.')) {
         xstring c;
         c.nset(p, static_cast<int>(len));
         out.Append(c.get());
      }
      p += len;
   }
}

bool has_dotdot(const char *p)
{
   while(*p) {
      while(*p == '/')
         p++;
      if(!*p)
         break;
      const char *end = strchr(p, '/');
      size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
      if(len == 2 && p[0] == '.' && p[1] == '.')
         return true;
      p += len;
   }
   return false;
}

void start_at_home(const char *home, Location &loc)
{
   if(home && home[0] == '/') {
      loc.tilde = false;
      split_into(home, loc.comps);
   } else {
      loc.tilde = true;
   }
}

// "~user" or "~user/...": a home directory that is never known.
bool is_user_home(const char *p)
{
   return p[0] == '~' && p[1] && p[1] != '/';
}

void locate(const char *path, const char *cwd, const char *home, Location &loc)
{
   if(path[0] == '/') {
      split_into(path, loc.comps);
      return;
   }
   if(path[0] == '~') {
      start_at_home(home, loc);
      split_into(path + 1, loc.comps);
      return;
   }
   if(cwd && cwd[0] == '/') {
      split_into(cwd, loc.comps);
   } else if(cwd && is_user_home(cwd)) {
      loc.tilde = true;
      split_into(cwd, loc.comps);
   } else if(cwd && cwd[0] == '~') {
      start_at_home(home, loc);
      split_into(cwd + 1, loc.comps);
   } else {
      start_at_home(home, loc);
   }
   split_into(path, loc.comps);
}

bool is_prefix_of(const Location &a, const Location &b)
{
   if(a.comps.Count() > b.comps.Count())
      return false;
   for(int i = 0; i < a.comps.Count(); i++) {
      if(strcmp(a.comps[i], b.comps[i]) != 0)
         return false;
   }
   return true;
}

} // namespace

ApiStatus fs_check_mutation_target(const char *path, const char *cwd, const char *home, const char *field)
{
   if(!path || !*path)
      return api_bad_arg("path is empty", field);
   if(has_dotdot(path))
      return api_bad_arg("'..' is not allowed in a path that is changed", field);
   if(is_user_home(path))
      return api_bad_arg("a user's home directory cannot be the target", field);

   if(path[0] == '~') {
      StringSet below_home;   // "~" and "~/" name the home directory itself
      split_into(path + 1, below_home);
      if(below_home.Count() == 0)
         return api_bad_arg("the home directory cannot be the target", field);
   }

   Location target;
   locate(path, cwd, home, target);
   if(target.comps.Count() == 0)
      return api_bad_arg("the root or home directory cannot be the target", field);

   // Where the session is. A cwd that is empty or not absolute and not "~..."
   // means the home directory, as on a new session.
   Location here;
   locate("", cwd, home, here);

   if(target.tilde != here.tilde) {
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
         "cannot tell where this is: change to an absolute directory first", field);
   }
   if(is_prefix_of(target, here))
      return api_bad_arg("the current directory and its parents cannot be the target", field);
   return ApiStatus::Ok();
}

} // namespace lftp_api
