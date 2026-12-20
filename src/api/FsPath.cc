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

bool fs_has_dotdot_component(const char *path)
{
   if(!path)
      return false;
   const char *p = path;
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

namespace {

// What a location is counted from. ROOT is the file system root (the home
// directory too, when it is known and absolute). TILDE is the home directory
// while it is not known. USER is "~user", PLAIN a base that does not start with
// '/' or '~' (an FTP server may report "C:/Users/alice"). Locations of
// different bases cannot be compared.
enum base_t { BASE_ROOT, BASE_TILDE, BASE_USER, BASE_PLAIN };

struct Location {
   base_t base;
   StringSet comps;
   Location() : base(BASE_ROOT) {}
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

// "~user" or "~user/...": a home directory that is never known.
bool is_user_home(const char *p)
{
   return p[0] == '~' && p[1] && p[1] != '/';
}

// "~" or "~/...".
bool is_own_home(const char *p)
{
   return p[0] == '~' && (!p[1] || p[1] == '/');
}

void start_at_home(const char *home, Location &loc)
{
   if(!home || !*home) {
      loc.base = BASE_TILDE;
   } else {
      loc.base = home[0] == '/' ? BASE_ROOT : BASE_PLAIN;
      split_into(home, loc.comps);
   }
}

// Where the session is: a new session (empty cwd) and "~..." are in the home
// directory; any other cwd that is not absolute is a base of its own.
void locate_cwd(const char *cwd, const char *home, Location &loc)
{
   if(!cwd || !*cwd) {
      start_at_home(home, loc);
   } else if(cwd[0] == '/') {
      loc.base = BASE_ROOT;
      split_into(cwd, loc.comps);
   } else if(is_own_home(cwd)) {
      start_at_home(home, loc);
      split_into(cwd + 1, loc.comps);
   } else {
      loc.base = is_user_home(cwd) ? BASE_USER : BASE_PLAIN;
      split_into(cwd, loc.comps);
   }
}

void locate(const char *path, const char *cwd, const char *home, Location &loc)
{
   if(path[0] == '/') {
      loc.base = BASE_ROOT;
      split_into(path, loc.comps);
   } else if(path[0] == '~') {
      start_at_home(home, loc);
      split_into(path + 1, loc.comps);
   } else {
      locate_cwd(cwd, home, loc);
      split_into(path, loc.comps);
   }
}

// The components of a path as typed, read as if its base were the root: "~" is
// the home directory when that is known, even if it does not start with '/'.
void as_if_absolute(const char *path, const char *home, StringSet &out)
{
   if(!path || !*path || is_own_home(path)) {
      if(home && *home)
         split_into(home, out);
      if(path && *path)
         split_into(path + 1, out);
   } else {
      split_into(path, out);
   }
}

bool is_prefix_of(const StringSet &a, const StringSet &b)
{
   if(a.Count() > b.Count())
      return false;
   for(int i = 0; i < a.Count(); i++) {
      if(strcmp(a[i], b[i]) != 0)
         return false;
   }
   return true;
}

} // namespace

ApiStatus fs_check_mutation_target(const char *path, const char *cwd, const char *home, const char *field)
{
   if(!path || !*path)
      return api_bad_arg("path is empty", field);
   if(fs_has_dotdot_component(path))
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

   // The home directory and its parents, whichever way they are spelled. A home
   // of "/" has no components and adds nothing to the rule for the root.
   if(target.base == BASE_ROOT && home && home[0] == '/') {
      Location home_loc;
      home_loc.base = BASE_ROOT;
      split_into(home, home_loc.comps);
      if(is_prefix_of(target.comps, home_loc.comps))
         return api_bad_arg("the home directory and its parents cannot be the target", field);
   }

   Location here;
   locate_cwd(cwd, home, here);

   // Where the target or the cwd cannot be placed in the file system, the
   // comparison below is blind. Read both as if they were absolute and refuse a
   // target that is the cwd, the home directory or one of their parents.
   if(target.base == BASE_USER || target.base == BASE_PLAIN || here.base == BASE_USER || here.base == BASE_PLAIN) {
      StringSet typed, session, home_comps;
      as_if_absolute(path, home, typed);
      as_if_absolute(cwd, home, session);
      if(home && *home)
         split_into(home, home_comps);
      if(is_prefix_of(typed, session) || (home_comps.Count() > 0 && is_prefix_of(typed, home_comps)))
         return api_bad_arg("the current directory, the home directory and their parents cannot be the target", field);
   }

   if(target.base != here.base) {
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
         "cannot tell where this is: change to an absolute directory first", field);
   }
   if(is_prefix_of(target.comps, here.comps))
      return api_bad_arg("the current directory and its parents cannot be the target", field);
   return ApiStatus::Ok();
}

} // namespace lftp_api
