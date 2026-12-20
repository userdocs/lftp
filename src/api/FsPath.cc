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

// How the paths of this call are written. UNIX: the cwd starts with '/', is
// "~"-based or empty, and the home starts with '/' or is empty; '\' is an
// ordinary character and case matters. WINDOWS: the cwd, the home or the target
// has a drive ("X:") as its first component; all three are reduced to one form
// first. UNKNOWN: anything else (for example "DISK$USER:[ALICE]").
enum path_mode { MODE_UNIX, MODE_WINDOWS, MODE_UNKNOWN };

// What a location is counted from. ROOT is a known place (the home directory
// too, when it is known). HOME is the home directory while it is not known.
// USER is "~user". OTHER is a form that is not understood. Locations of
// different bases cannot be compared.
enum base_t { BASE_ROOT, BASE_HOME, BASE_USER, BASE_OTHER };

struct Location {
   base_t base;
   StringSet comps;
   Location() : base(BASE_ROOT) {}
};

enum kind_t { KIND_EMPTY, KIND_OWN_HOME, KIND_USER, KIND_ROOTED, KIND_RELATIVE };

bool is_sep(char c, path_mode m)
{
   return c == '/' || (m == MODE_WINDOWS && c == '\\');
}

bool is_drive(const char *p, size_t len)
{
   return len == 2 && p[1] == ':' && ((p[0] >= 'a' && p[0] <= 'z') || (p[0] >= 'A' && p[0] <= 'Z'));
}

// True when the first component, not counting empty ones and ".", is a drive.
// '/' and '\' both separate here: this decides the mode.
bool starts_with_drive(const char *p)
{
   while(*p) {
      while(*p == '/' || *p == '\\')
         p++;
      if(!*p)
         break;
      const char *end = p;
      while(*end && *end != '/' && *end != '\\')
         end++;
      size_t len = static_cast<size_t>(end - p);
      if(!(len == 1 && p[0] == '.'))
         return is_drive(p, len);
      p = end;
   }
   return false;
}

// Appends the components of p. Empty ones and "." are dropped. In windows form
// '\' separates too, the letters are lowered and a drive in front is dropped.
void split_into(const char *p, path_mode m, StringSet &out)
{
   bool first = true;
   while(*p) {
      while(is_sep(*p, m))
         p++;
      if(!*p)
         break;
      const char *end = p;
      while(*end && !is_sep(*end, m))
         end++;
      size_t len = static_cast<size_t>(end - p);
      if(!(len == 1 && p[0] == '.')) {
         if(!(first && m == MODE_WINDOWS && is_drive(p, len))) {
            xstring c;
            for(size_t i = 0; i < len; i++) {
               char ch = p[i];
               if(m == MODE_WINDOWS && ch >= 'A' && ch <= 'Z')
                  ch = static_cast<char>(ch - 'A' + 'a');
               c.append(ch);
            }
            out.Append(c.get());
         }
         first = false;
      }
      p = end;
   }
}

path_mode choose_mode(const char *path, const char *cwd, const char *home)
{
   if(starts_with_drive(path) || starts_with_drive(cwd) || starts_with_drive(home))
      return MODE_WINDOWS;
   bool cwd_ok = !*cwd || cwd[0] == '/' || cwd[0] == '~';
   bool home_ok = !*home || home[0] == '/';
   return (cwd_ok && home_ok) ? MODE_UNIX : MODE_UNKNOWN;
}

kind_t kind_of(const char *p, path_mode m)
{
   if(!*p)
      return KIND_EMPTY;
   if(p[0] == '~')
      return (!p[1] || is_sep(p[1], m)) ? KIND_OWN_HOME : KIND_USER;
   if(is_sep(p[0], m))
      return KIND_ROOTED;
   if(m == MODE_WINDOWS && starts_with_drive(p))
      return KIND_ROOTED;
   return KIND_RELATIVE;
}

bool has_dotdot(const char *p, path_mode m)
{
   StringSet comps;
   split_into(p, m, comps);
   for(int i = 0; i < comps.Count(); i++) {
      if(!strcmp(comps[i], ".."))
         return true;
   }
   return false;
}

void home_location(const char *home, path_mode m, Location &loc)
{
   if(!*home) {
      loc.base = BASE_HOME;
      return;
   }
   loc.base = m == MODE_UNKNOWN ? BASE_OTHER : BASE_ROOT;
   split_into(home, m, loc.comps);
}

// Where the session is: a new session (empty cwd) and "~..." are in the home
// directory; any other cwd that is not rooted is a form of its own.
void cwd_location(const char *cwd, const char *home, path_mode m, Location &loc)
{
   switch(kind_of(cwd, m)) {
   case KIND_EMPTY:
      home_location(home, m, loc);
      break;
   case KIND_OWN_HOME:
      home_location(home, m, loc);
      split_into(cwd + 1, m, loc.comps);
      break;
   case KIND_USER:
      loc.base = BASE_USER;
      split_into(cwd, m, loc.comps);
      break;
   case KIND_ROOTED:
      loc.base = BASE_ROOT;
      split_into(cwd, m, loc.comps);
      break;
   case KIND_RELATIVE:
      loc.base = m == MODE_UNKNOWN ? BASE_OTHER : BASE_ROOT;
      split_into(cwd, m, loc.comps);
      break;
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
   cwd = api_nz(cwd);
   home = api_nz(home);

   path_mode mode = choose_mode(path, cwd, home);
   if(mode == MODE_WINDOWS && has_dotdot(path, mode))
      return api_bad_arg("'..' is not allowed in a path that is changed", field);

   kind_t kind = kind_of(path, mode);
   if(kind == KIND_USER)
      return api_bad_arg("a user's home directory cannot be the target", field);

   Location target;
   if(kind == KIND_OWN_HOME) {
      StringSet below_home;   // "~" and "~/" name the home directory itself
      split_into(path + 1, mode, below_home);
      if(below_home.Count() == 0)
         return api_bad_arg("the home directory cannot be the target", field);
      if(mode == MODE_UNKNOWN) {
         return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
            "cannot tell where '~' is: use an absolute path", field);
      }
      home_location(home, mode, target);
      split_into(path + 1, mode, target.comps);
   } else if(kind == KIND_ROOTED) {
      target.base = BASE_ROOT;
      split_into(path, mode, target.comps);
   } else {
      cwd_location(cwd, home, mode, target);
      split_into(path, mode, target.comps);
   }
   if(target.comps.Count() == 0)
      return api_bad_arg("the root or home directory cannot be the target", field);

   // The home directory and its parents, whichever way they are spelled. A home
   // of "/" has no components and adds nothing to the rule for the root.
   Location home_loc;
   home_location(home, mode, home_loc);
   if(home_loc.base != BASE_HOME && home_loc.base == target.base && is_prefix_of(target.comps, home_loc.comps))
      return api_bad_arg("the home directory and its parents cannot be the target", field);

   Location here;
   cwd_location(cwd, home, mode, here);
   if(here.base == target.base && is_prefix_of(target.comps, here.comps))
      return api_bad_arg("the current directory and its parents cannot be the target", field);

   // Where the target is counted from another place than the cwd, or where an
   // absolute path cannot be placed at all, it may still be the cwd.
   if(target.base != here.base || (mode == MODE_UNKNOWN && kind == KIND_ROOTED)) {
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
         "cannot tell where this is: change to an absolute directory first", field);
   }
   return ApiStatus::Ok();
}

} // namespace lftp_api
