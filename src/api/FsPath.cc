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
#include <ctype.h>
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
      // "~x" is a home directory, "bm:x", "slot:x" and "file:x" are URLs: with
      // nothing before them they would not be valid operands, so they get "./".
      if(*name == '~' || api_looks_like_url(name))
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
   bool rooted;   // the base is a root: ".." there stays there
   bool lost;     // not comparable with anything, not even a name below it
   Location() : base(BASE_ROOT), rooted(false), lost(false) {}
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

// Length of a component without the trailing dots and spaces Windows ignores.
size_t trimmed_len(const char *p, size_t len)
{
   while(len > 0 && (p[len - 1] == '.' || p[len - 1] == ' '))
      len--;
   return len;
}

// Finds the next component that is not empty or "."; p moves behind it.
bool next_component(const char *&p, path_mode m, const char *&comp, size_t &len)
{
   for(;;) {
      while(is_sep(*p, m))
         p++;
      if(!*p)
         return false;
      comp = p;
      while(*p && !is_sep(*p, m))
         p++;
      len = static_cast<size_t>(p - comp);
      if(!(len == 1 && comp[0] == '.'))
         return true;
   }
}

bool is_dotdot(const char *p, size_t len)
{
   return len == 2 && p[0] == '.' && p[1] == '.';
}

// Removes the last component for a "..". Above a root there is only the root;
// above any other base (its name is the first component, except for HOME) the
// location is lost.
void go_up(Location &loc)
{
   int n = loc.comps.Count();
   if(n > 0)
      loc.comps.Remove(n - 1);
   if(loc.rooted)
      return;
   if(n == 0 || (n == 1 && loc.base != BASE_HOME))
      loc.lost = true;
}

// Appends the components of p. Empty ones and "." are dropped, ".." is collapsed
// by text. In Windows mode '\' separates too, a drive in front is dropped if
// `drive` is set, trailing dots and spaces go, ASCII letters are lowered, and all
// bytes of other characters become equal (their case is not known). There, a
// component of only dots and spaces, or one with a ':', can be anything: lost.
void descend(Location &loc, const char *p, path_mode m, bool drive)
{
   const char *comp;
   size_t len;
   bool first = true;
   while(next_component(p, m, comp, len)) {
      bool skip = first && drive && m == MODE_WINDOWS && is_drive(comp, len);
      first = false;
      if(skip)
         continue;
      if(is_dotdot(comp, len)) {
         go_up(loc);
         continue;
      }
      if(m == MODE_WINDOWS) {
         len = trimmed_len(comp, len);
         if(len == 0 || memchr(comp, ':', len)) {
            loc.lost = true;
            continue;
         }
      }
      xstring c;
      for(size_t i = 0; i < len; i++) {
         char ch = comp[i];
         if(m == MODE_WINDOWS) {
            if(ch >= 'A' && ch <= 'Z')
               ch = static_cast<char>(ch - 'A' + 'a');
            else if(static_cast<unsigned char>(ch) >= 0x80)
               ch = static_cast<char>(0x80);
         }
         c.append(ch);
      }
      loc.comps.Append(c.get());
   }
}

// A generated short name such as "ALICE~1" or "PROGRA~1.DIR": 1 to 6 characters,
// '~', digits, then nothing or an extension. It may name any long name.
bool is_short_name(const char *p, size_t len)
{
   int chars = 0;
   for(size_t i = 0; i < len; i++) {
      if(p[i] == '~' && i > 0 && chars <= 6) {
         size_t j = i + 1;
         while(j < len && p[j] >= '0' && p[j] <= '9')
            j++;
         if(j > i + 1 && (j == len || p[j] == '.'))
            return true;
      }
      if((static_cast<unsigned char>(p[i]) & 0xC0) != 0x80)   // not inside a UTF-8 character
         chars++;
   }
   return false;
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
   const char *comp;
   size_t len;
   while(next_component(p, m, comp, len)) {
      if(is_dotdot(comp, len))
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
   loc.rooted = kind_of(home, m) == KIND_ROOTED;
   loc.base = (loc.rooted || m != MODE_UNKNOWN) ? BASE_ROOT : BASE_OTHER;
   descend(loc, home, m, true);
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
      descend(loc, cwd + 1, m, false);
      break;
   case KIND_USER:
      loc.base = BASE_USER;
      descend(loc, cwd, m, false);
      break;
   case KIND_ROOTED:
      loc.base = BASE_ROOT;
      loc.rooted = true;
      descend(loc, cwd, m, true);
      break;
   case KIND_RELATIVE:
      loc.base = m == MODE_UNKNOWN ? BASE_OTHER : BASE_ROOT;
      descend(loc, cwd, m, false);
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

// A cwd or home that is neither rooted nor "~"-based ("DISK$USER:[ALICE]").
bool is_foreign_dir(const char *dir)
{
   return *dir && dir[0] != '/' && dir[0] != '~';
}

// The target against a directory of the session: it may not be that directory or one
// above it, and where the two cannot be compared it may still be.
ApiStatus check_against_dir(const Location &target, const Location &dir, path_mode mode, kind_t kind,
                            const char *field)
{
   if(dir.base == target.base && is_prefix_of(target.comps, dir.comps))
      return api_bad_arg("the current directory and its parents cannot be the target", field);

   // Where the target is counted from another place than the cwd, or where an
   // absolute path cannot be placed at all, it may still be the cwd.
   if(target.base != dir.base || (mode == MODE_UNKNOWN && kind == KIND_ROOTED)) {
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
         "cannot tell where this is: change to an absolute directory first", field);
   }
   return ApiStatus::Ok();
}

// Windows mode: spellings of a target that can name something else than their
// text says.
ApiStatus check_windows_target(const char *path, const char *field)
{
   const char *p = path;
   const char *comp;
   size_t len;
   bool first = true, stream = false, short_name = false;
   while(next_component(p, MODE_WINDOWS, comp, len)) {
      bool drive = first && is_drive(comp, len);
      first = false;
      if(drive)
         continue;
      len = trimmed_len(comp, len);
      if(len == 0)
         return api_bad_arg("a name of only dots and spaces is not allowed in a path that is changed", field);
      stream = stream || memchr(comp, ':', len);
      short_name = short_name || is_short_name(comp, len);
   }
   if(stream) {
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
         "cannot tell what a ':' after the drive means on this server", field);
   }
   if(short_name)
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "cannot tell what a short (8.3) name stands for", field);
   if(is_sep(path[0], MODE_WINDOWS) && is_sep(path[1], MODE_WINDOWS) && !first)
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "cannot compare a network path", field);
   return ApiStatus::Ok();
}

} // namespace

ApiStatus fs_check_mutation_target(const char *path, const char *cwd, const char *home, const char *field,
                                   const char *also)
{
   if(!path || !*path)
      return api_bad_arg("path is empty", field);
   if(fs_has_dotdot_component(path))
      return api_bad_arg("'..' is not allowed in a path that is changed", field);
   cwd = api_nz(cwd);
   home = api_nz(home);

   path_mode mode = choose_mode(path, cwd, home);
   if(also) {
      // the stricter of the two ways of writing paths
      const path_mode other = choose_mode(path, also, home);
      if(other == MODE_WINDOWS || (other == MODE_UNKNOWN && mode == MODE_UNIX))
         mode = other;
   }
   if(mode == MODE_WINDOWS && has_dotdot(path, mode))
      return api_bad_arg("'..' is not allowed in a path that is changed", field);

   kind_t kind = kind_of(path, mode);
   if(kind == KIND_USER)
      return api_bad_arg("a user's home directory cannot be the target", field);

   if(mode == MODE_WINDOWS) {
      ApiStatus st = check_windows_target(path, field);
      if(!st.ok())
         return st;
   }

   Location home_loc, here, held, target;
   home_location(home, mode, home_loc);
   cwd_location(cwd, home, mode, here);
   if(also)
      cwd_location(also, home, mode, held);
   if(kind == KIND_OWN_HOME) {
      Location below_home;   // "~" and "~/" name the home directory itself
      descend(below_home, path + 1, mode, false);
      if(below_home.comps.Count() == 0)
         return api_bad_arg("the home directory cannot be the target", field);
      home_location(home, mode, target);
      descend(target, path + 1, mode, false);
   } else if(kind == KIND_ROOTED) {
      target.rooted = true;
      descend(target, path, mode, true);
      if(target.comps.Count() == 0)
         return api_bad_arg("the root cannot be the target", field);
   } else {
      Location below_cwd;
      descend(below_cwd, path, mode, false);
      if(below_cwd.comps.Count() == 0)
         return api_bad_arg("the current directory cannot be the target", field);
      cwd_location(cwd, home, mode, target);
      descend(target, path, mode, false);
   }

   if(mode == MODE_UNKNOWN) {
      if(!strcmp(path, cwd) || !strcmp(path, home) || (also && !strcmp(path, also)))
         return api_bad_arg("the current and the home directory cannot be the target", field);
      if(kind == KIND_OWN_HOME) {
         return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
            "cannot tell where '~' is: use a name in the current directory", field);
      }
      // Only a cwd or home of a form of its own ("DISK$USER:[ALICE]") makes the
      // brackets and colons of a target mean something else than a name: a "~bob"
      // base is a Unix one, and "a[1].txt" there is a plain name.
      const bool foreign = is_foreign_dir(cwd) || is_foreign_dir(home) || (also && is_foreign_dir(also));
      // Which of two such forms holds the other cannot be seen in them.
      if(also && strcmp(cwd, also) != 0 && (is_foreign_dir(cwd) || is_foreign_dir(also))) {
         return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
            "cannot tell where this is: change to an absolute directory first", field);
      }
      if(foreign && strpbrk(path, ":[]<>\\")) {
         return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
            "cannot tell where this is: use a plain name in the current directory", field);
      }
   }
   if(here.lost || home_loc.lost || held.lost) {
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
         "cannot tell where the current or the home directory is: change to an absolute directory first", field);
   }

   // The home directory and its parents, whichever way they are spelled. A home
   // of "/" has no components and adds nothing to the rule for the root.
   if(home_loc.base != BASE_HOME && home_loc.base == target.base && is_prefix_of(target.comps, home_loc.comps))
      return api_bad_arg("the home directory and its parents cannot be the target", field);
   ApiStatus st = check_against_dir(target, here, mode, kind, field);
   if(st.ok() && also)
      st = check_against_dir(target, held, mode, kind, field);
   return st;
}

namespace {

// Components for the case-blind comparison of an FTP path: ASCII letters lowered,
// trailing dots dropped, ".." collapsed by text. A component of only dots, or a
// ".." above the first component, makes the path "lost".
void fold_path(const char *p, StringSet &comps, bool &lost)
{
   const char *comp;
   size_t len;
   while(next_component(p, MODE_UNIX, comp, len)) {
      if(is_dotdot(comp, len)) {
         int n = comps.Count();
         if(n == 0)
            lost = true;
         else
            comps.Remove(n - 1);
         continue;
      }
      size_t keep = len;
      while(keep > 0 && comp[keep - 1] == '.')
         keep--;
      if(keep == 0) {
         lost = true;
         continue;
      }
      xstring c;
      for(size_t i = 0; i < keep; i++) {
         char ch = comp[i];
         if(ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
         c.append(ch);
      }
      comps.Append(c.get());
   }
}

// "~", "~/x" and "~/" become home + rest; text that does not start with '~' stays.
// False when the home is needed and not known.
bool expand_home(const char *p, const char *home, xstring &out)
{
   if(p[0] == '~' && (!p[1] || p[1] == '/')) {
      if(home[0] != '/')
         return false;
      out.setf("%s/%s", home, p + 1);
      return true;
   }
   out.set(p);
   return true;
}

} // namespace

bool fs_ftp_name_is_vms(const char *name)
{
   name = api_nz(name);
   if(name[0] == '[')
      return true;
   size_t n = 0;
   while(name[n] && (isalnum(static_cast<unsigned char>(name[n])) || name[n] == '$' || name[n] == '_' || name[n] == '-'))
      n++;
   return n > 0 && name[n] == ':' && name[n + 1] == '[';
}

ApiStatus fs_check_ftp_alias(const char *path, const char *cwd, const char *home, const char *field,
                             const char *also)
{
   path = api_nz(path);
   cwd = api_nz(cwd);
   home = api_nz(home);

   // "[DIR]" and "NAME:[DIR]" are VMS directory specifications, as the whole target and
   // as the name that is sent once the directory before it has been entered.
   xstring holder, leaf;
   fs_split(path, holder, leaf);
   if(fs_ftp_name_is_vms(path) || fs_ftp_name_is_vms(leaf))
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "cannot tell what a VMS directory specification stands for", field);

   // The three as absolute paths, where that can be told; what cannot is left to
   // fs_check_mutation_target(), which refused or accepted it by its own rules.
   xstring here, home_abs, target;
   const bool home_known = home[0] == '/';
   if(!expand_home(*cwd ? cwd : "~", home, here))
      here.set("");
   if(home_known)
      home_abs.set(home);
   if(path[0] == '/') {
      target.set(path);
   } else if(path[0] == '~') {
      if(!expand_home(path, home, target))
         return ApiStatus::Ok();
   } else if(here.length() > 0 && here.get()[0] == '/') {
      target.setf("%s/%s", here.get(), path);
   } else {
      return ApiStatus::Ok();
   }

   StringSet t, c, h;
   bool t_lost = false, c_lost = false, h_lost = false;
   fold_path(target, t, t_lost);
   if(here.length() > 0 && here.get()[0] == '/')
      fold_path(here, c, c_lost);
   else
      c_lost = true;
   if(home_known)
      fold_path(home_abs, h, h_lost);
   else
      h_lost = true;
   // A target that cannot be told apart from its parents is not compared at all.
   if(t_lost)
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "cannot tell what this path stands for on this server", field);
   bool near_also = false;
   if(also) {
      xstring held;
      if(expand_home(*also ? also : "~", home, held) && held.get()[0] == '/') {
         StringSet a;
         bool a_lost = false;
         fold_path(held, a, a_lost);
         near_also = !a_lost && is_prefix_of(t, a);
      }
   }
   const bool near_cwd = !c_lost && is_prefix_of(t, c);
   const bool near_home = !h_lost && is_prefix_of(t, h);
   if(near_cwd || near_home || near_also) {
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
         "this may be the current or the home directory, spelled in another case: change directory first", field);
   }
   return ApiStatus::Ok();
}

} // namespace lftp_api
