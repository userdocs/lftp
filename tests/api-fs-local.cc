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
#include <assert.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/ApiText.h"
#include "api/BookmarkAliasCacheService.h"
#include "api/ConfinedDir.h"
#include "api/FilesystemService.h"
#include "api/FsBackend.h"
#include "api/FsMutate.h"
#include "api/FsOperation.h"
#include "api/FsPath.h"
#include "api/FsTree.h"
#include "api/LocalFsBackend.h"
#include "api/SessionSlotService.h"
#include "FileAccess.h"
#include "FileSet.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "xarray.h"
#include "xstring.h"
#include "private-home.h"

char *program_name;

using namespace lftp_api;

// LocalFsBackend::ChangeMode() falls back to fchmod() where fchmodat() cannot be told not to
// follow a link. The systems the tests run on can, so this definition gives the other answer
// while it is asked to; then it can also put a link in the place of `chmod_swap_path`, as
// another process might between the look at the name and the open.
static bool chmod_refuses_nofollow = false;
static int chmod_refusals = 0;
static const char *chmod_swap_path = 0, *chmod_swap_target = 0;

#ifdef __GLIBC__
# define LIBC_NOTHROW __THROW
#else
# define LIBC_NOTHROW
#endif

extern "C" int fchmodat(int dir_fd, const char *path, mode_t mode, int flags) LIBC_NOTHROW
{
   if(chmod_refuses_nofollow && (flags & AT_SYMLINK_NOFOLLOW)) {
      chmod_refusals++;
      if(chmod_swap_path)
         assert(unlink(chmod_swap_path) == 0 && symlink(chmod_swap_target, chmod_swap_path) == 0);
      errno = ENOTSUP;
      return -1;
   }
   typedef int (*fchmodat_t)(int, const char *, mode_t, int);
   static const fchmodat_t real = reinterpret_cast<fchmodat_t>(dlsym(RTLD_NEXT, "fchmodat"));
   assert(real != 0);
   return real(dir_fd, path, mode, flags);
}

static int count_open_descriptors()
{
   int n = 0;
   for(int fd = 0; fd < 1024; fd++) {
      if(fcntl(fd, F_GETFD) != -1)
         n++;
   }
   return n;
}

// An oracle for fs_check_mutation_target that shares no code and no modes with
// it. The target, the cwd and the home are reduced by one aggressive normaliser,
// and an accepted target must not be the cwd, the home or a parent of either.
struct OraclePath {
   char c[32][80];
   int n;
   bool lost;   // a ".." left the part of the path that is known
};

static bool oracle_is_sep(char ch, bool fold)
{
   return ch == '/' || (fold && ch == '\\');
}

static bool oracle_has_drive(const char *s)
{
   s += strspn(s, "/\\");
   while(s[0] == '.' && (s[1] == '/' || s[1] == '\\')) {
      s++;
      s += strspn(s, "/\\");
   }
   return ((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z')) && s[1] == ':';
}

// Slashes, the drive, "." and "..". With fold (a drive in any of the three) also
// what only Windows ignores: the direction of the slash, trailing dots and
// spaces, the case of ASCII letters and the value of other bytes.
static void oracle_reduce(const char *s, bool fold, OraclePath &out)
{
   bool rooted = oracle_is_sep(s[0], fold) || oracle_has_drive(s);
   out.n = 0;
   out.lost = false;
   if(oracle_has_drive(s))
      s = strchr(s, ':') + 1;
   while(*s) {
      char cur[80];
      size_t len = 0;
      for(; *s && !oracle_is_sep(*s, fold); s++) {
         assert(len < sizeof(cur) - 1);
         char ch = *s;
         if(fold && ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
         if(fold && (ch & 0x80))
            ch = '?';
         cur[len++] = ch;
      }
      if(*s)
         s++;
      cur[len] = 0;
      if(!strcmp(cur, "..")) {
         if(out.n > 0)
            out.n--;
         if(out.n == 0 && !rooted)
            out.lost = true;
         continue;
      }
      while(fold && len > 0 && (cur[len - 1] == '.' || cur[len - 1] == ' '))
         cur[--len] = 0;
      if(len == 0 || !strcmp(cur, "."))
         continue;
      assert(out.n < 32);
      (void)snprintf(out.c[out.n++], sizeof(out.c[0]), "%s", cur);
   }
}

static bool oracle_is_prefix(const OraclePath &a, const OraclePath &b)
{
   if(a.n > b.n)
      return false;
   for(int i = 0; i < a.n; i++) {
      if(strcmp(a.c[i], b.c[i]) != 0)
         return false;
   }
   return true;
}

static bool oracle_is_tilde(const char *s, bool fold)
{
   return s[0] == '~' && (!s[1] || oracle_is_sep(s[1], fold));
}

static void oracle_expand(const char *s, const char *home, bool fold, xstring &out)
{
   if(*home && oracle_is_tilde(s, fold))
      out.setf("%s/%s", home, s + 1);
   else
      out.set(s);
}

// What is wrong with having accepted the target, or NULL.
static const char *oracle_objection(const char *target, const char *cwd, const char *home)
{
   bool fold = oracle_has_drive(target) || oracle_has_drive(cwd) || oracle_has_drive(home);
   xstring here, reading;
   oracle_expand(*cwd ? cwd : "~", home, fold, here);
   // The applicable reading: "~" text joins to the home; text that starts with a
   // separator or has a ':' in its first component is as typed (which the
   // normaliser makes the same as joined to "/"); other text joins to the cwd.
   if(target[0] == '~')
      oracle_expand(target, home, fold, reading);
   else if(oracle_is_sep(target[0], fold) || target[strcspn(target, ":/\\")] == ':')
      reading.set(target);
   else
      reading.setf("%s/%s", here.get(), target);

   OraclePath t, c, h;
   oracle_reduce(reading, fold, t);
   oracle_reduce(here, fold, c);
   oracle_reduce(home, fold, h);
   if(t.lost || c.lost || h.lost)
      return "a '..' leaves the known part of a path";
   if((target[0] == '/' || target[0] == '~') && (reading[0] == '~') != (here[0] == '~'))
      return "cannot be compared with the cwd";
   if(oracle_is_prefix(t, c))
      return "the cwd or a parent of it";
   if(t.n == 0 || (*home && oracle_is_prefix(t, h)))
      return "the home directory or a parent of it";
   return 0;
}

static void test_mutation_grid()
{
   static const char *const targets[] = {
      "", ".", "./", "..", "a/../b", "x", "./x", "a/b", "a//b/", "alice", "./alice", "ALICE", "bob", "home", "pub", "PUB",
      "pub2", "users", "Users", "srv", "~", "~/", "~/x", "~/pub", "~/PUB", "~/pub2", "~bob", "~bob/x", "./~", "./~x", "~\\x",
      "/", "//", "/x", "/srv", "/srv/", "//srv//x", "/home", "/home/alice", "/home/Alice", "/home/alice/pub",
      "/home/alice/pub/x", "/Users", "/Users/alice", "/C:/Users", "/C:/Users/alice", "/c:/users/alice", "C:", "C:/", "C:/x",
      "C:/Users", "C:/Users/alice", "C:\\Users\\alice", "c:\\users", "D:/Users/alice", "d:/x", "C:/Users/alice/pub/",
      "C:/Users//alice/./pub", "\\", "\\Users\\alice", ".\\", "x\\..", "a\\b", "./C:/Users", "c:/users/alice/pub",
      "DISK$USER:[ALICE]", "[ALICE]x", "flash:/", "alice.", "alice ", "alice...", "bob.", "...", ".. ", "ALICE~1",
      "alice::$INDEX_ALLOCATION", "C:alice", "\xc3\xa9lodie", "//C:/Users", "a:", "/srv/a:"
   };
   static const char *const cwds[] = {
      "", "~", "~/pub", "~bob", "~bob/sub", "/", "/srv", "/srv//", "/home", "/home/alice", "/home/alice/pub", "/Users",
      "C:/Users", "C:/Users/alice/pub", "c:/users/alice/pub", "/C:/Users/alice/pub", "C:\\Users\\alice", "DISK$USER:[ALICE]",
      "DISK$USER:[BOB]", "flash:/", "rel/dir", "/home/alice/..", "~/..", "~/a/../..", "~bob/..", "C:/Users/alice/.."
   };
   static const char *const homes[] = {
      "", "/", "/home/alice", "C:/Users/alice", "/C:/Users/alice", "c:/users/alice/", "DISK$USER:[ALICE]", "/srv",
      "C:/Users/\xc3\x89lodie", "flash:/", "/home/alice/pub/.."
   };
   int combinations = 0, accepted = 0, wrong = 0;
   for(size_t t = 0; t < sizeof(targets) / sizeof(targets[0]); t++) {
      for(size_t c = 0; c < sizeof(cwds) / sizeof(cwds[0]); c++) {
         for(size_t h = 0; h < sizeof(homes) / sizeof(homes[0]); h++) {
            ApiStatus st = fs_check_mutation_target(targets[t], cwds[c], homes[h], "path");
            combinations++;
            if(!st.ok()) {
               assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT || st.code == LFTP_API_ERR_CONFLICT);
               continue;
            }
            accepted++;
            const char *why = oracle_objection(targets[t], cwds[c], homes[h]);
            if(why) {
               wrong++;
               (void)fprintf(stderr, "target '%s' cwd '%s' home '%s' was accepted: %s\n", targets[t], cwds[c], homes[h], why);
            }
         }
      }
   }
   (void)fprintf(stderr, "mutation grid: %d combinations, %d accepted, %d wrong\n", combinations, accepted, wrong);
   assert(wrong == 0);
   assert(accepted > 200);
}

static void test_operand_rules()
{
   // fs_check_operand
   assert(fs_check_operand("", true, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_operand(0, true, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(!strcmp(fs_check_operand("", true, "paths[0]").field, "paths[0]"));
   xstring big;
   for(int i = 0; i < 4096; i++)
      big.append('x');
   assert(fs_check_operand(big, true, "path").ok());
   big.append('x');
   assert(big.length() == 4097);
   assert(fs_check_operand(big, true, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_operand(big, false, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   static const char *const urls[] = { "bm:x", "slot:x", "file:/etc", "ftp://h/x", "SFTP://h/x" };
   for(size_t i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) {
      assert(fs_check_operand(urls[i], true, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(fs_check_operand(urls[i], false, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   assert(fs_check_operand("a\nb", false, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_operand("a\rb", false, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_operand("a\x7f", false, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_operand("a\nb", true, "path").ok());
   assert(fs_check_operand("100%0A", true, "path").ok());
   assert(fs_check_operand("100%0A", false, "path").ok());
   assert(fs_check_operand("a:b", true, "path").ok());
   assert(fs_check_operand("a:b", false, "path").ok());
   assert(fs_check_operand("dir/file.txt", false, "path").ok());

   // fs_name_is_operable
   static const char *const bad_names[] = { "", ".", "..", "a/b", "../x", "/etc", "a/" };
   for(size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++) {
      assert(!fs_name_is_operable(bad_names[i], true));
      assert(!fs_name_is_operable(bad_names[i], false));
   }
   assert(!fs_name_is_operable(0, true));
   assert(fs_name_is_operable("a\nb", true));
   assert(!fs_name_is_operable("a\nb", false));
   assert(!fs_name_is_operable("a\rb", false));
   assert(!fs_name_is_operable("a\x7f", false));
   assert(fs_name_is_operable("~bob", true));
   assert(fs_name_is_operable("...", false));
   assert(fs_name_is_operable("a b", false));

   // fs_check_mutation_target
   const char *cwd = "/home/alice/pub";
   const char *home = "/home/alice";
   static const char *const refused[] = {
      "", "/", "//", ".", "./", "~", "~/", "~bob", "~bob/x", "..", "a/../b", "../x",
      "/home/alice/pub", "/home/alice/pub/", "/home/alice", "/home", "~/pub", "./.", "~/.", "/home/./alice"
   };
   for(size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
      ApiStatus st = fs_check_mutation_target(refused[i], cwd, home, "path");
      if(st.code != LFTP_API_ERR_INVALID_ARGUMENT)
         (void)fprintf(stderr, "target '%s' gave code %d\n", refused[i], static_cast<int>(st.code));
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(!strcmp(st.field, "path"));
   }
   static const char *const accepted[] = {
      "a", "./a", "~/other", "/home/alice/pub/x", "/home/alicex", "./~bob", "a/b/", "/tmp/x", "~/pub/x"
   };
   for(size_t i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
      ApiStatus st = fs_check_mutation_target(accepted[i], cwd, home, "path");
      if(!st.ok())
         (void)fprintf(stderr, "target '%s' was refused\n", accepted[i]);
      assert(st.ok());
   }
   // A new remote session: cwd "~", home not known yet.
   assert(fs_check_mutation_target("a", "~", "", "path").ok());
   assert(fs_check_mutation_target("~/a", "~", "", "path").ok());
   assert(fs_check_mutation_target("a", "", "", "path").ok());
   assert(fs_check_mutation_target("~", "~", "", "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target(".", "~", "", "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target("/x", "~", "", "path").code == LFTP_API_ERR_CONFLICT);
   assert(fs_check_mutation_target("~/a", "/x", "", "path").code == LFTP_API_ERR_CONFLICT);
   assert(fs_check_mutation_target("/", "~", "", "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   // With the home known, "~" in the cwd means the home.
   assert(fs_check_mutation_target("/home/alice", "~", home, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target("/home/alice/x", "~", home, "path").ok());
   assert(fs_check_mutation_target("/home", "~/pub", home, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   // A cwd of "~bob" is an unknown place: absolute targets cannot be compared.
   assert(fs_check_mutation_target("/home/bob", "~bob", home, "path").code == LFTP_API_ERR_CONFLICT);
   assert(fs_check_mutation_target("x", "~bob", home, "path").ok());

   // The home directory is refused whatever the cwd and however it is spelled.
   assert(fs_check_mutation_target("/home/alice", "/srv", home, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target("/home", "/srv", home, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target("alice", "/home", home, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target("/home/alice/", "/srv", home, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target("/home/alice/x", "/srv", home, "path").ok());
   assert(fs_check_mutation_target("/home/alicex", "/srv", home, "path").ok());
   assert(fs_check_mutation_target("/srv/x", "/srv", home, "path").ok());
   assert(fs_check_mutation_target("/home/alice", "~bob", home, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   // A home of "/" adds nothing to the rule for the root.
   assert(fs_check_mutation_target("/x", "/srv", "/", "path").ok());
   assert(fs_check_mutation_target("x", "/", "/", "path").ok());
   assert(fs_check_mutation_target("/", "/srv", "/", "path").code == LFTP_API_ERR_INVALID_ARGUMENT);

   // A cwd or home that does not start with '/' (an FTP server may report
   // "C:/Users/alice/pub") is a place that cannot be compared with "/..." or
   // "~...": nothing that names it, its parents or the home may be accepted.
   const char *dos_home = "C:/Users/alice";
   const char *dos_cwd = "C:/Users/alice/pub";
   static const char *const dos_refused[] = { "~/pub", "C:/Users/alice", "C:/Users/alice/pub", "C:/", "C:", "./C:/Users" };
   for(size_t i = 0; i < sizeof(dos_refused) / sizeof(dos_refused[0]); i++) {
      ApiStatus st = fs_check_mutation_target(dos_refused[i], dos_cwd, dos_home, "path");
      if(st.code != LFTP_API_ERR_INVALID_ARGUMENT)
         (void)fprintf(stderr, "dos target '%s' gave code %d\n", dos_refused[i], static_cast<int>(st.code));
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   assert(fs_check_mutation_target("x", dos_cwd, dos_home, "path").ok());
   assert(fs_check_mutation_target("~/pub/x", dos_cwd, dos_home, "path").ok());
   // Windows-style paths are compared without the drive: "/x" is "C:/x".
   assert(fs_check_mutation_target("/x", dos_cwd, dos_home, "path").ok());
   assert(fs_check_mutation_target("~/x", dos_cwd, "", "path").code == LFTP_API_ERR_CONFLICT);
   assert(fs_check_mutation_target("/C:/Users/alice/pub", dos_cwd, dos_home, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   // The home alone is not absolute: a new session sits in it.
   assert(fs_check_mutation_target("C:/Users/alice", "", dos_home, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target("~", "", dos_home, "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target("x", "", dos_home, "path").ok());
   assert(fs_check_mutation_target("~/x", "~", dos_home, "path").ok());
   assert(fs_check_mutation_target("/x", "~", dos_home, "path").ok());
   // "~bob" is somewhere else, not the home.
   assert(fs_check_mutation_target("~/bob", "~bob", "", "path").code == LFTP_API_ERR_CONFLICT);
   assert(fs_check_mutation_target("~/bob", "~bob", home, "path").code == LFTP_API_ERR_CONFLICT);
   assert(fs_check_mutation_target("~/bob", "~bob", dos_home, "path").code == LFTP_API_ERR_CONFLICT);

   // Windows-style paths: the drive, the case and the direction of the slash do
   // not tell two places apart. Each row is cwd, home, then targets that must be
   // refused (INVALID_ARGUMENT or CONFLICT) and targets that must be accepted.
   static const struct {
      const char *cwd;
      const char *home;
      const char *refused[8];
      const char *accepted[4];
   } win_rows[] = {
      { "C:/Users", "C:/Users/alice", { "alice", "./alice", "ALICE", 0 }, { "x", 0 } },
      { "/srv", "C:/Users/alice", { "/Users/alice", "/C:/Users/alice", "C:/Users/alice", "c:\\users", 0 }, { "x", 0 } },
      { "/Users", "C:/Users/alice", { "alice", 0 }, { "x", 0 } },
      { "C:/Users/alice/pub", "C:/Users/alice",
        { "c:/users/alice", "C:\\Users\\alice", "x\\..", "~/PUB", "D:/Users/alice", 0 }, { "x", "pub2", "~/pub2", 0 } },
      { "c:/users/alice/pub", "C:/Users/alice", { "~/pub", 0 }, { "x", 0 } },
      { "/C:/Users/alice/pub", "/C:/Users/alice", { "/c:/users/alice", "/C:/Users", "~/pub", ".\\", 0 }, { "x", 0 } },
      { "~", "", { "/x", "C:/x", 0 }, { "x", 0 } },
      { "~bob", "/home/alice", { "~/bob", "/home/bob", 0 }, { "x", "home", 0 } },
      { "/srv", "/home/alice", { 0 }, { "/home/Alice", "a\\b", "x", 0 } },
   };
   for(size_t r = 0; r < sizeof(win_rows) / sizeof(win_rows[0]); r++) {
      for(int i = 0; win_rows[r].refused[i]; i++) {
         ApiStatus st = fs_check_mutation_target(win_rows[r].refused[i], win_rows[r].cwd, win_rows[r].home, "path");
         if(st.ok())
            (void)fprintf(stderr, "cwd '%s' home '%s': target '%s' was accepted\n", win_rows[r].cwd, win_rows[r].home, win_rows[r].refused[i]);
         assert(!st.ok());
         assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT || st.code == LFTP_API_ERR_CONFLICT);
      }
      for(int i = 0; win_rows[r].accepted[i]; i++) {
         ApiStatus st = fs_check_mutation_target(win_rows[r].accepted[i], win_rows[r].cwd, win_rows[r].home, "path");
         if(!st.ok())
            (void)fprintf(stderr, "cwd '%s' home '%s': target '%s' was refused\n", win_rows[r].cwd, win_rows[r].home, win_rows[r].accepted[i]);
         assert(st.ok());
      }
   }

   // Exact codes: the unknown mode, ".." in the cwd or the home, and the other
   // spellings a Windows server takes for the same name.
   static const lftp_api_err_t INVAL = LFTP_API_ERR_INVALID_ARGUMENT, CONFL = LFTP_API_ERR_CONFLICT, ACCEPT = LFTP_API_OK;
   static const char *const vms_home = "DISK$USER:[ALICE]";
   static const char *const elodie = "C:/Users/\xc3\x89lodie";
   static const struct {
      const char *cwd;
      const char *home;
      const char *target;
      lftp_api_err_t code;
   } code_rows[] = {
      { "DISK$USER:[BOB]", vms_home, "DISK$USER:[ALICE]", INVAL },
      { "DISK$USER:[BOB]", vms_home, "DISK$USER:[BOB]", INVAL },
      { "~", vms_home, "DISK$USER:[ALICE]", INVAL },
      { "~", vms_home, "DISK$USER:[000000]", CONFL },
      { "~", vms_home, "[ALICE]", CONFL },
      { "~", vms_home, "a]", CONFL },
      { "~", vms_home, "<ALICE", CONFL },
      { "~", vms_home, "ALICE>", CONFL },
      { "~", vms_home, "a\\b", CONFL },
      { "~", vms_home, "x", ACCEPT },
      { "flash:/", "flash:/", "flash:/", INVAL },
      { "flash:/", "flash:/", "flash:", CONFL },
      { "flash:/", "flash:/", "x", ACCEPT },
      { "flash:/", "flash:/alice", "alice", INVAL },
      { "flash:/a/..", "flash:/alice", "alice", INVAL },
      { "flash:/..", "flash:/", "x", CONFL },
      { "DISK$USER:[BOB]/..", vms_home, "x", CONFL },

      { "/home/alice/..", home, "alice", INVAL },
      { "/home/alice/..", home, "./alice", INVAL },
      { "/home/alice/..", home, "bob", ACCEPT },
      { "/home/alice/..", home, "/home", INVAL },
      { "~/..", home, "alice", INVAL },
      { "~/..", home, "./alice", INVAL },
      { "~/..", home, "bob", ACCEPT },
      { "~/..", home, "/home", INVAL },
      { "~/..", "", "x", CONFL },
      { "~/..", "", "/x", CONFL },
      { "~/..", "", "~/x", CONFL },
      { "~/a/..", "", "x", ACCEPT },
      { "~/a/../..", home, "alice", INVAL },
      { "~/a/../..", "", "x", CONFL },
      { "~bob/..", home, "x", CONFL },
      { "~bob/..", home, "/srv", CONFL },
      { "~bob/a/..", home, "x", ACCEPT },
      { "/..", home, "home", INVAL },
      { "/srv", "/home/alice/pub/..", "/home/alice", INVAL },
      { "/srv", "/home/alice/pub/..", "/home/alice/pub", ACCEPT },
      { "/home/alice/..", home, "../x", INVAL },
      { "C:/Users/alice/..", dos_home, "alice", INVAL },

      { "C:/Users", dos_home, "alice.", INVAL },
      { "C:/Users", dos_home, "alice ", INVAL },
      { "C:/Users", dos_home, "alice...", INVAL },
      { "C:/Users", dos_home, "bob.", ACCEPT },
      { "C:/Users", dos_home, "...", INVAL },
      { "C:/Users", dos_home, ".. ", INVAL },
      { "C:/Users", dos_home, "bob/.. /alice", INVAL },
      { "C:/Users", "C:/Users/alice.", "alice", INVAL },
      { "C:/Users./", dos_home, "alice", INVAL },
      { "C:/Users", dos_home, "ALICE~1", CONFL },
      { "C:/Users", dos_home, "alice~12.ext/x", CONFL },
      { "C:/Users", dos_home, "alicebob~1", ACCEPT },
      { "C:/Users", dos_home, "bob~", ACCEPT },
      { "C:/Users", dos_home, "bob~1x", ACCEPT },
      { "C:/Users", dos_home, "alice::$INDEX_ALLOCATION", CONFL },
      { "C:/Users", dos_home, "C:alice", CONFL },
      { "C:/Users", dos_home, "//localhost/C$/Users", CONFL },
      { "C:/Users", dos_home, "\\\\localhost\\C$", CONFL },
      { "C:Users", dos_home, "alice", CONFL },
      { "C:/Users", elodie, "\xc3\xa9lodie", INVAL },
      { "C:/Users", elodie, "elodie", ACCEPT },

      { "/srv", home, "a:", INVAL },
      { "/srv", home, "/srv/a:", ACCEPT },
   };
   int wrong_rows = 0;
   for(size_t r = 0; r < sizeof(code_rows) / sizeof(code_rows[0]); r++) {
      ApiStatus st = fs_check_mutation_target(code_rows[r].target, code_rows[r].cwd, code_rows[r].home, "path");
      if(st.code != code_rows[r].code) {
         wrong_rows++;
         (void)fprintf(stderr, "cwd '%s' home '%s' target '%s': code %d, not %d\n", code_rows[r].cwd, code_rows[r].home,
            code_rows[r].target, static_cast<int>(st.code), static_cast<int>(code_rows[r].code));
      }
   }
   assert(wrong_rows == 0);

   // fs_has_dotdot_component
   assert(!fs_has_dotdot_component(0));
   assert(!fs_has_dotdot_component(""));
   assert(!fs_has_dotdot_component("/a/b..c/.../d/.e/..f"));
   assert(fs_has_dotdot_component(".."));
   assert(fs_has_dotdot_component("/a/../b"));
   assert(fs_has_dotdot_component("a//../b"));
   assert(fs_has_dotdot_component("a/.."));
   assert(fs_has_dotdot_component("a/../"));

   // fs_join
   xstring out;
   fs_join("", "~x", out);
   assert(!strcmp(out, "./~x"));
   fs_join("", "x", out);
   assert(!strcmp(out, "x"));
   fs_join("a", "b", out);
   assert(!strcmp(out, "a/b"));
   fs_join("a/", "b", out);
   assert(!strcmp(out, "a/b"));
   fs_join("/", "b", out);
   assert(!strcmp(out, "/b"));
   fs_join("/", "~b", out);
   assert(!strcmp(out, "/~b"));
   fs_join("~", "b", out);
   assert(!strcmp(out, "~/b"));
   out.set("p");
   fs_join(out, "q", out);   // the result may replace an argument
   assert(!strcmp(out, "p/q"));

   // fs_split
   xstring parent, leaf;
   fs_split("a/b", parent, leaf);
   assert(!strcmp(parent, "a") && !strcmp(leaf, "b"));
   fs_split("a/b///", parent, leaf);
   assert(!strcmp(parent, "a") && !strcmp(leaf, "b"));
   fs_split("a", parent, leaf);
   assert(!strcmp(parent, "") && !strcmp(leaf, "a"));
   fs_split("/a", parent, leaf);
   assert(!strcmp(parent, "/") && !strcmp(leaf, "a"));
   fs_split("/", parent, leaf);
   assert(!strcmp(parent, "/") && !strcmp(leaf, ""));
   fs_split("//", parent, leaf);
   assert(!strcmp(parent, "/") && !strcmp(leaf, ""));
   fs_split("/a/b//c/", parent, leaf);
   assert(!strcmp(parent, "/a/b") && !strcmp(leaf, "c"));
   fs_split("", parent, leaf);
   assert(!strcmp(parent, "") && !strcmp(leaf, ""));
   fs_split("~x", parent, leaf);
   assert(!strcmp(parent, "") && !strcmp(leaf, "~x"));
}

static void test_errno_mapping()
{
   struct Row { int err; lftp_api_err_t code; };
   static const Row rows[] = {
      { ENOENT, LFTP_API_ERR_NOT_FOUND },
      { EACCES, LFTP_API_ERR_POLICY_DENIED },
      { EPERM, LFTP_API_ERR_POLICY_DENIED },
      { EROFS, LFTP_API_ERR_POLICY_DENIED },
      { ELOOP, LFTP_API_ERR_POLICY_DENIED },
      { EEXIST, LFTP_API_ERR_CONFLICT },
      { ENOTEMPTY, LFTP_API_ERR_CONFLICT },
      { EBUSY, LFTP_API_ERR_CONFLICT },
      { ENOTDIR, LFTP_API_ERR_INVALID_ARGUMENT },
      { EISDIR, LFTP_API_ERR_INVALID_ARGUMENT },
      { EINVAL, LFTP_API_ERR_INVALID_ARGUMENT },
      { ENAMETOOLONG, LFTP_API_ERR_INVALID_ARGUMENT },
      { EIO, LFTP_API_ERR_INTERNAL },
      { ENOSPC, LFTP_API_ERR_INTERNAL },
   };
   for(size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
      ApiStatus st = fs_errno_status(rows[i].err, "what happened", "path");
      assert(st.code == rows[i].code);
      assert(st.sys_errno == rows[i].err);
      assert(!strcmp(st.message, "what happened"));
      assert(!strcmp(st.field, "path"));
   }
}

static void make_dir(const xstring &path)
{
   int rc = mkdir(path, 0700);
   assert(rc == 0);
}

static void make_file(const xstring &path)
{
   int fd = open(path, O_CREAT | O_WRONLY, 0600);
   assert(fd >= 0);
   assert(close(fd) == 0);
}

static void make_link(const char *target, const xstring &path)
{
   int rc = symlink(target, path);
   assert(rc == 0);
}

static void remove_name(const xstring &path)
{
   int rc = unlink(path);
   assert(rc == 0);
}

static void rename_to(const xstring &from, const xstring &to)
{
   int rc = rename(from, to);
   assert(rc == 0);
}

static bool same_directory(int fd, const char *path)
{
   struct stat a, b;
   if(fstat(fd, &a) != 0 || stat(path, &b) != 0)
      return false;
   return S_ISDIR(a.st_mode) && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

static bool lists_name(int fd, const char *name)
{
   int d = dup(fd);
   assert(d >= 0);
   DIR *dir = fdopendir(d);
   assert(dir != 0);
   bool found = false;
   while(struct dirent *e = readdir(dir)) {
      if(!strcmp(e->d_name, name))
         found = true;
   }
   closedir(dir);
   return found;
}

static void test_confined_dir_walk()
{
   char tmpl[] = "/tmp/lftp-api-fsl-XXXXXX";
   char *made = mkdtemp(tmpl);
   assert(made != 0);
   char *real = realpath(made, 0);
   assert(real != 0);
   xstring base(real);
   free(real);

   // base/root/a/b, base/root/other/b, base/root/file, base/root/link -> a
   // base/outside/b, base/root-x/b (a sibling that shares the root's name as prefix)
   xstring root;     root.setf("%s/root", base.get());
   xstring a;        a.setf("%s/root/a", base.get());
   xstring ab;       ab.setf("%s/root/a/b", base.get());
   xstring other;    other.setf("%s/root/other", base.get());
   xstring otherb;   otherb.setf("%s/root/other/b", base.get());
   xstring file;     file.setf("%s/root/file", base.get());
   xstring link;     link.setf("%s/root/link", base.get());
   xstring outside;  outside.setf("%s/outside", base.get());
   xstring outsideb; outsideb.setf("%s/outside/b", base.get());
   xstring sibling;  sibling.setf("%s/root-x", base.get());
   xstring siblingb; siblingb.setf("%s/root-x/b", base.get());
   xstring a_moved;  a_moved.setf("%s/root/a.moved", base.get());
   make_dir(root);
   make_dir(a);
   make_dir(ab);
   make_dir(other);
   make_dir(otherb);
   make_file(file);
   make_link("a", link);
   make_dir(outside);
   make_dir(outsideb);
   make_dir(sibling);
   make_dir(siblingb);
   xstring ab_marker;      ab_marker.setf("%s/root/a/b/marker", base.get());
   xstring outsideb_marker; outsideb_marker.setf("%s/outside/b/marker", base.get());
   make_file(ab_marker);

   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(root).ok());
   policy.Seal();

   int before = count_open_descriptors();

   // The path is as canonical as ValidateLocalPath makes it.
   xstring_c canon;
   assert(policy.ValidateLocalPath(ab, &canon).ok());
   assert(!strcmp(canon, ab));

   {
      ConfinedDir d;
      assert(d.Fd() == -1);
      ApiStatus st = d.Open(policy, canon, true);
      assert(st.ok());
      assert(d.Fd() >= 0);
      assert(same_directory(d.Fd(), ab));
      assert(lists_name(d.Fd(), "marker"));
      // Reopening replaces the descriptor and leaks none.
      int after_first = count_open_descriptors();
      assert(d.Open(policy, canon, true).ok());
      assert(count_open_descriptors() == after_first);
      d.Close();
      assert(d.Fd() == -1);
      d.Close();   // idempotent
   }
   {
      // Without for_reading the descriptor is good for *at() calls and fstat.
      ConfinedDir d;
      assert(d.Open(policy, canon, false).ok());
      assert(same_directory(d.Fd(), ab));
      struct stat st;
      assert(fstatat(d.Fd(), "marker", &st, AT_SYMLINK_NOFOLLOW) == 0);
      assert(S_ISREG(st.st_mode));
   }
   {
      // The root itself, and Release().
      ConfinedDir d;
      assert(d.Open(policy, root, true).ok());
      assert(same_directory(d.Fd(), root));
      assert(lists_name(d.Fd(), "a"));
      int fd = d.Release();
      assert(fd >= 0);
      assert(d.Fd() == -1);
      assert(same_directory(fd, root));
      assert(close(fd) == 0);
      assert(d.Open(policy, root, false).ok());
      assert(same_directory(d.Fd(), root));
   }
   assert(count_open_descriptors() == before);

   // A symlink that is already there is refused, whatever it points to.
   {
      ConfinedDir d;
      ApiStatus st = d.Open(policy, link, true);
      assert(st.code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Fd() == -1);
      xstring below;
      below.setf("%s/b", link.get());
      assert(d.Open(policy, below, true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Fd() == -1);
   }

   // A component swapped for a symlink after the path was checked.
   rename_to(a, a_moved);
   make_link(outside, a);
   {
      ConfinedDir d;
      ApiStatus st = d.Open(policy, canon, true);
      assert(st.code == LFTP_API_ERR_POLICY_DENIED);
      assert(st.sys_errno == ELOOP);
      assert(d.Fd() == -1);
      // The directory the link points to must not even be reachable as a leaf.
      assert(d.Open(policy, a, true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Open(policy, a, false).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Fd() == -1);
   }
   // The same swap for a link to another place inside the root.
   remove_name(a);
   make_link(other, a);
   {
      ConfinedDir d;
      assert(d.Open(policy, canon, true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Open(policy, canon, false).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Fd() == -1);
   }
   // A relative link, and a dangling one.
   remove_name(a);
   make_link("../outside", a);
   {
      ConfinedDir d;
      assert(d.Open(policy, canon, true).code == LFTP_API_ERR_POLICY_DENIED);
   }
   remove_name(a);
   make_link("no-such-target", a);
   {
      ConfinedDir d;
      assert(d.Open(policy, canon, true).code == LFTP_API_ERR_POLICY_DENIED);
   }
   remove_name(a);
   rename_to(a_moved, a);
   {
      ConfinedDir d;
      assert(d.Open(policy, canon, true).ok());   // restored: the walk works again
      assert(same_directory(d.Fd(), ab));
   }

   // Other errors.
   {
      ConfinedDir d;
      xstring missing;
      missing.setf("%s/root/a/zzz/b", base.get());
      ApiStatus st = d.Open(policy, missing, true);
      assert(st.code == LFTP_API_ERR_NOT_FOUND);
      assert(st.sys_errno == ENOENT);
      missing.setf("%s/root/zzz", base.get());
      assert(d.Open(policy, missing, false).code == LFTP_API_ERR_NOT_FOUND);

      xstring below_file;
      below_file.setf("%s/root/file/x", base.get());
      st = d.Open(policy, below_file, true);
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(st.sys_errno == ENOTDIR);
      assert(d.Open(policy, file, true).code == LFTP_API_ERR_INVALID_ARGUMENT);

      assert(d.Open(policy, outside, true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Open(policy, outsideb, true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Open(policy, sibling, true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Open(policy, siblingb, true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Open(policy, base, true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Open(policy, "/", true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Open(policy, "relative/path", true).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(d.Open(policy, "", true).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(d.Open(policy, 0, true).code == LFTP_API_ERR_INVALID_ARGUMENT);
      xstring dotdot;
      dotdot.setf("%s/root/a/../a", base.get());
      assert(d.Open(policy, dotdot, true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Fd() == -1);
   }
   assert(count_open_descriptors() == before);

   // ContainingRoot looks at text only.
   assert(policy.ContainingRoot(root) != 0);
   assert(!strcmp(policy.ContainingRoot(ab), root));
   assert(!strcmp(policy.ContainingRoot(root), root));
   assert(policy.ContainingRoot(sibling) == 0);
   assert(policy.ContainingRoot(base) == 0);
   assert(policy.ContainingRoot("") == 0);
   assert(policy.ContainingRoot(0) == 0);

   // Nested roots: the walk starts at the outermost, so swapping a component
   // between the two roots cannot lead into an unrelated directory that has a
   // "b" of its own.
   ApiPolicy nested;
   assert(nested.ClearAllowedLocalDirs().ok());
   assert(nested.AddAllowedLocalDir(ab).ok());     // inner first: order must not matter
   assert(nested.AddAllowedLocalDir(root).ok());
   nested.Seal();
   assert(!strcmp(nested.ContainingRoot(ab), root));
   assert(!strcmp(nested.ContainingRoot(root), root));
   {
      ConfinedDir d;
      assert(d.Open(nested, ab, true).ok());
      assert(same_directory(d.Fd(), ab));
   }
   rename_to(a, a_moved);
   make_link(outside, a);
   make_file(outsideb_marker);
   {
      ConfinedDir d;
      // Through the link, root/a/b would be the other "b" and a perfectly
      // good directory under no allowed root; the walk must not get there.
      assert(d.Open(nested, ab, true).code == LFTP_API_ERR_POLICY_DENIED);
      assert(d.Fd() == -1);
   }
   remove_name(a);
   make_link(other, a);   // a directory inside the root that also has a "b"
   {
      ConfinedDir d;
      assert(d.Open(nested, ab, true).code == LFTP_API_ERR_POLICY_DENIED);
   }
   remove_name(a);
   rename_to(a_moved, a);
   {
      ConfinedDir d;
      assert(d.Open(nested, ab, true).ok());
   }
   assert(count_open_descriptors() == before);

   // clean up
   remove_name(outsideb_marker);
   remove_name(ab_marker);
   remove_name(link);
   remove_name(file);
   int rc = rmdir(ab);
   assert(rc == 0);
   assert(rmdir(a) == 0);
   assert(rmdir(otherb) == 0);
   assert(rmdir(other) == 0);
   assert(rmdir(root) == 0);
   assert(rmdir(outsideb) == 0);
   assert(rmdir(outside) == 0);
   assert(rmdir(siblingb) == 0);
   assert(rmdir(sibling) == 0);
   assert(rmdir(base) == 0);
}

// ---- local backend ---------------------------------------------------------

static void make_base(xstring &base)
{
   char tmpl[] = "/tmp/lftp-api-fsb-XXXXXX";
   char *made = mkdtemp(tmpl);
   assert(made != 0);
   char *real = realpath(made, 0);
   assert(real != 0);
   base.set(real);
   free(real);
}

static void join_path(xstring &out, const xstring &dir, const char *name)
{
   out.setf("%s/%s", dir.get(), name);
}

static void write_text(const xstring &path, const char *text)
{
   int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
   assert(fd >= 0);
   size_t n = strlen(text);
   assert(write(fd, text, n) == static_cast<ssize_t>(n));
   assert(close(fd) == 0);
}

// Removes a tree without ever following a symlink. Test clean-up only.
static void remove_all(const char *path)
{
   struct stat st;
   if(lstat(path, &st) != 0)
      return;
   if(S_ISDIR(st.st_mode)) {
      DIR *dir = opendir(path);
      if(dir) {
         while(struct dirent *e = readdir(dir)) {
            if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
               continue;
            xstring child;
            child.setf("%s/%s", path, e->d_name);
            remove_all(child);
         }
         closedir(dir);
      }
      (void)rmdir(path);
   } else {
      (void)unlink(path);
   }
}

// Sets HOME for one test (NULL unsets it) and puts the old value back.
class HomeGuard {
   char *saved;
   HomeGuard(const HomeGuard &);
   HomeGuard &operator=(const HomeGuard &);
public:
   explicit HomeGuard(const char *value)
   {
      const char *old = getenv("HOME");
      saved = old ? strdup(old) : 0;
      Set(value);
   }
   ~HomeGuard()
   {
      Set(saved);
      free(saved);
   }
   static void Set(const char *value)
   {
      if(value)
         assert(setenv("HOME", value, 1) == 0);
      else
         assert(unsetenv("HOME") == 0);
   }
};

static fs_poll_t run_poll(FsBackend &b, ApiStatus *err, int *polls = 0)
{
   int n = 0;
   fs_poll_t r;
   do {
      r = b.Poll(err);
      n++;
   } while(r == FS_PENDING && n < 100000);
   if(polls)
      *polls = n;
   return r;
}

// The one place that turns a failed openat() of a path component into an errno.
static void test_open_dir_step()
{
   xstring base, p;
   make_base(base);
   join_path(p, base, "dir");
   make_dir(p);
   join_path(p, base, "file");
   make_file(p);
   join_path(p, base, "link");
   make_link("dir", p);
   join_path(p, base, "dangling");
   make_link("nowhere", p);
   const int parent = open(base, O_RDONLY | O_DIRECTORY);
   assert(parent >= 0);
#ifdef O_PATH
   static const int accesses[] = { O_RDONLY, O_PATH };
#else
   static const int accesses[] = { O_RDONLY };
#endif
   for(size_t i = 0; i < sizeof(accesses) / sizeof(accesses[0]); i++) {
      int err = 0;
      int fd = fs_open_dir_step(parent, "dir", accesses[i], &err);
      assert(fd >= 0);
      assert(close(fd) == 0);
      assert(fs_open_dir_step(parent, "missing", accesses[i], &err) == -1 && err == ENOENT);
      assert(fs_open_dir_step(parent, "file", accesses[i], &err) == -1 && err == ENOTDIR);
      assert(fs_open_dir_step(parent, "link", accesses[i], &err) == -1 && err == ELOOP);
      assert(fs_open_dir_step(parent, "dangling", accesses[i], &err) == -1 && err == ELOOP);
   }
   assert(close(parent) == 0);
   remove_all(base);
}

// Resolves, lists and returns the set (the caller deletes it).
static FileSet *list_path(LocalFsBackend &be, const char *operand, bool follow_leaf, bool itself, bool *was_dir)
{
   xstring resolved;
   assert(be.Resolve(operand, follow_leaf, &resolved).ok());
   assert(be.StartList(resolved, itself, false, 0).ok());
   ApiStatus err;
   fs_poll_t r = run_poll(be, &err);
   if(r != FS_READY)
      (void)fprintf(stderr, "listing '%s' failed: %s\n", operand, err.message.get());
   assert(r == FS_READY);
   FileSet *set = be.TakeList(was_dir);
   assert(set != 0);
   return set;
}

static void test_local_listing()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "file");
   write_text(p, "hello");
   assert(chmod(p, 0640) == 0);
   join_path(p, root, "dir");
   make_dir(p);
   join_path(p, root, "dir/inner");
   write_text(p, "x");
   join_path(p, root, "link");
   make_link("dir", p);
   join_path(p, root, "dangling");
   make_link("nowhere", p);
   join_path(p, root, "fifo");
   assert(mkfifo(p, 0600) == 0);
   join_path(p, root, "a\nb");
   write_text(p, "");
   join_path(p, root, "~tilde");
   write_text(p, "");
   join_path(p, root, "-dash");
   write_text(p, "");

   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(root).ok());
   policy.Seal();

   int before = count_open_descriptors();
   {
      LocalFsBackend be(policy, root);
      FsBackend &fb = be;
      assert(fb.IsLocal());
      assert(fb.TakeAccess() == 0);
      xstring_c cwd, home;
      HomeGuard guard(0);   // no HOME: the home of the session is not known
      fb.GetLocation(&cwd, &home);
      assert(!strcmp(cwd, root));
      assert(home && !*home);

      // A call without a started operation fails.
      ApiStatus err;
      assert(be.Poll(&err) == FS_FAILED);
      assert(!err.ok());

      // The session directory, with every kind of entry.
      bool was_dir = false;
      FileSet *set = list_path(be, ".", true, false, &was_dir);
      assert(was_dir);
      assert(set->count() == 8);
      struct stat st;
      FileInfo *fi = set->FindByName("file");
      assert(fi);
      join_path(p, root, "file");
      assert(stat(p, &st) == 0);
      assert(fi->Has(FileInfo::TYPE) && fi->filetype == FileInfo::NORMAL);
      assert(fi->Has(FileInfo::SIZE) && fi->size == 5);
      assert(fi->Has(FileInfo::MODE) && (fi->mode & 07777) == 0640);
      assert(fi->Has(FileInfo::NLINKS) && fi->nlinks == 1);
      assert(fi->Has(FileInfo::DATE) && fi->date.ts == st.st_mtime);
      assert(fi->Has(FileInfo::USER) && fi->Has(FileInfo::GROUP));
      assert(fi->user && *fi->user && fi->group && *fi->group);
      fi = set->FindByName("dir");
      assert(fi && fi->Has(FileInfo::TYPE) && fi->filetype == FileInfo::DIRECTORY);
      fi = set->FindByName("link");
      assert(fi && fi->Has(FileInfo::TYPE) && fi->filetype == FileInfo::SYMLINK);
      assert(fi->Has(FileInfo::SYMLINK_DEF) && !strcmp(fi->symlink, "dir"));
      fi = set->FindByName("dangling");
      assert(fi && fi->Has(FileInfo::TYPE) && fi->filetype == FileInfo::SYMLINK);
      assert(!strcmp(fi->symlink, "nowhere"));
      fi = set->FindByName("fifo");
      assert(fi && !fi->Has(FileInfo::TYPE));
      assert(fi->Has(FileInfo::SIZE) && fi->Has(FileInfo::MODE) && fi->Has(FileInfo::DATE));
      assert(set->FindByName("a\nb"));
      assert(set->FindByName("~tilde"));
      assert(set->FindByName("-dash"));
      assert(!set->FindByName("."));
      assert(!set->FindByName(".."));
      assert(!set->FindByName("./file"));
      delete set;
      // The set is handed over once.
      assert(be.TakeList(&was_dir) == 0);

      // A symlink listed as itself is the link; its target is listed after
      // resolving with follow_leaf.
      set = list_path(be, "link", false, true, &was_dir);
      assert(!was_dir);
      assert(set->count() == 1);
      fi = set->FindByName("link");
      assert(fi && fi->filetype == FileInfo::SYMLINK && !strcmp(fi->symlink, "dir"));
      delete set;
      set = list_path(be, "link", true, false, &was_dir);
      assert(was_dir);
      assert(set->count() == 1);
      assert(set->FindByName("inner"));
      delete set;

      // A directory as itself, a file as a plain listing.
      set = list_path(be, "dir", false, true, &was_dir);
      assert(was_dir && set->count() == 1);
      fi = set->FindByName("dir");
      assert(fi && fi->filetype == FileInfo::DIRECTORY);
      delete set;
      set = list_path(be, "file", true, false, &was_dir);
      assert(!was_dir && set->count() == 1);
      assert(set->FindByName("file"));
      delete set;

      // The allowed root as itself: one directory entry, from its own descriptor.
      set = list_path(be, root, false, true, &was_dir);
      assert(was_dir && set->count() == 1);
      fi = set->FindByName("root");
      assert(fi && fi->filetype == FileInfo::DIRECTORY);
      delete set;
      set = list_path(be, root, true, false, &was_dir);
      assert(was_dir && set->count() == 8);
      delete set;

      // Operands that are not allowed or not there.
      xstring resolved;
      assert(be.Resolve("../x", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      assert(be.Resolve("dir/..", false, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      assert(be.Resolve("dir/../file", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      assert(be.Resolve("/etc", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      assert(be.Resolve("/etc", false, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      assert(be.Resolve("", true, &resolved).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(be.Resolve("dangling", true, &resolved).code != LFTP_API_OK);
      assert(be.Resolve("missing", true, &resolved).ok());
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(run_poll(be, &err) == FS_FAILED);
      assert(err.code == LFTP_API_ERR_NOT_FOUND);
      assert(be.TakeList(&was_dir) == 0);
      // Outside the roots even when started by hand.
      assert(be.StartList("/etc", false, false, 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(be.StartList("relative", false, false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

      // A change is made when it is polled: a missing file is NOT_FOUND there, a path
      // outside the roots POLICY_DENIED, and a relative one is refused at once. A read
      // is checked like a listing, and a directory is not a file.
      FsMutation m;
      m.kind = FsMutation::REMOVE_FILE;
      m.path.set(resolved);
      assert(be.StartMutation(m).ok());
      assert(run_poll(be, &err) == FS_FAILED && err.code == LFTP_API_ERR_NOT_FOUND);
      m.path.set("/etc/passwd");
      assert(be.StartMutation(m).ok());
      assert(run_poll(be, &err) == FS_FAILED && err.code == LFTP_API_ERR_POLICY_DENIED);
      m.path.set("relative");
      assert(be.StartMutation(m).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(be.StartRead("/etc/passwd", 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(be.StartRead("relative", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(be.StartRead(resolved, -1).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(be.StartRead(resolved, 0).ok());   // "missing": found out when it is opened
      assert(run_poll(be, &err) == FS_FAILED && err.code == LFTP_API_ERR_NOT_FOUND);
      assert(be.Resolve("dir", true, &resolved).ok());
      assert(be.StartRead(resolved, 0).ok());
      assert(run_poll(be, &err) == FS_FAILED && err.code == LFTP_API_ERR_INVALID_ARGUMENT);
      char rbuf[8];
      bool reof = true;
      assert(be.Read(rbuf, sizeof(rbuf), &reof) == -1 && !reof);

      // Aborting in the middle of a listing closes everything.
      be.Abort();
      assert(be.Poll(&err) == FS_FAILED);
   }
   assert(count_open_descriptors() == before);

   remove_all(base);
}

// "~" and "~/x" go through $HOME as `cd` does; "~tilde" is a plain name and a
// file called "~" is reached as "./~".
static void test_local_home_expansion()
{
   xstring base, root, outside, p, home_link;
   make_base(base);
   join_path(root, base, "root");
   join_path(outside, base, "outside");
   join_path(home_link, base, "homelink");
   make_dir(root);
   make_dir(outside);
   make_link(root, home_link);
   join_path(p, root, "x");
   write_text(p, "x");
   join_path(p, root, "~");
   write_text(p, "tilde");
   join_path(p, root, "~tilde");
   write_text(p, "t");
   join_path(p, root, "sub");
   make_dir(p);
   join_path(p, root, "sub/inner");
   write_text(p, "i");
   join_path(p, outside, "o");
   write_text(p, "o");

   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(root).ok());
   policy.Seal();

   int before = count_open_descriptors();
   {
      xstring resolved;
      xstring_c cwd, home;
      LocalFsBackend be(policy, root);

      // HOME inside the root: "~" is the home, "~/x" a file below it.
      {
         HomeGuard guard(root);
         assert(be.Resolve("~", true, &resolved).ok());
         assert(!strcmp(resolved, root));
         assert(be.Resolve("~/", true, &resolved).ok());
         assert(!strcmp(resolved, root));
         assert(be.Resolve("~/x", true, &resolved).ok());
         xstring want;
         join_path(want, root, "x");
         assert(!strcmp(resolved, want));
         assert(be.Resolve("~/x", false, &resolved).ok());
         assert(!strcmp(resolved, want));
         assert(be.Resolve("~/sub/inner", true, &resolved).ok());
         join_path(want, root, "sub/inner");
         assert(!strcmp(resolved, want));
         // A listing of "~" is the home directory.
         bool was_dir = false;
         FileSet *set = list_path(be, "~", true, false, &was_dir);
         assert(was_dir && set->count() == 4);
         assert(set->FindByName("x") && set->FindByName("~") && set->FindByName("~tilde"));
         delete set;
         // The session reports the home it expands to.
         be.GetLocation(&cwd, &home);
         assert(!strcmp(cwd, root));
         assert(!strcmp(home, root));

         // "~tilde" is a name below the cwd, not a user's home.
         assert(be.Resolve("~tilde", true, &resolved).ok());
         join_path(want, root, "~tilde");
         assert(!strcmp(resolved, want));
         // A file called "~" is reached as "./~".
         assert(be.Resolve("./~", true, &resolved).ok());
         join_path(want, root, "~");
         assert(!strcmp(resolved, want));
         set = list_path(be, "./~", true, false, &was_dir);
         assert(!was_dir && set->count() == 1 && set->FindByName("~"));
         assert(set->FindByName("~")->size == 5);
         delete set;
         // ".." after the home is refused as everywhere else.
         assert(be.Resolve("~/../x", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      }

      // HOME is a symlink to a directory inside the root: the session reports the real path.
      // The link was not added, so it lies outside and "~/x" does too ...
      {
         HomeGuard guard(home_link);
         be.GetLocation(&cwd, &home);
         assert(!strcmp(home, root));
         assert(be.Resolve("~/x", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);

         // ... and works when the folder was added by that name.
         ApiPolicy by_home;
         assert(by_home.AddAllowedLocalDir(home_link).ok() == false);   // it is the home
         HomeGuard none("/nonexistent-home");
         assert(by_home.AddAllowedLocalDir(home_link).ok());
         by_home.Seal();
         HomeGuard again(home_link);
         LocalFsBackend be_home(by_home, root);
         assert(be_home.Resolve("~/x", true, &resolved).ok());
         xstring want;
         join_path(want, root, "x");
         assert(!strcmp(resolved, want));
      }

      // HOME outside every allowed root: the confinement refuses it.
      {
         HomeGuard guard(outside);
         assert(be.Resolve("~", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
         assert(be.Resolve("~/o", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
         assert(be.Resolve("~/o", false, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
         // The session cwd still works.
         assert(be.Resolve("x", true, &resolved).ok());
         be.GetLocation(&cwd, &home);
         assert(!strcmp(home, outside));
      }

      // HOME unset, empty or not absolute: "~" cannot be expanded and no home is reported.
      static const char *const bad_homes[] = { 0, "", "relative/home" };
      for(size_t i = 0; i < sizeof(bad_homes) / sizeof(bad_homes[0]); i++) {
         HomeGuard guard(bad_homes[i]);
         assert(be.Resolve("~", true, &resolved).code == LFTP_API_ERR_INVALID_ARGUMENT);
         assert(be.Resolve("~/x", true, &resolved).code == LFTP_API_ERR_INVALID_ARGUMENT);
         // Plain names do not need HOME.
         assert(be.Resolve("~tilde", true, &resolved).ok());
         assert(be.Resolve("x", true, &resolved).ok());
         be.GetLocation(&cwd, &home);
         assert(home && !*home);
      }
   }

   // A session without a cwd: a relative operand is refused, never taken from
   // the process directory; an absolute one and "~" still work.
   {
      xstring resolved;
      xstring_c cwd, home;
      HomeGuard guard(root);
      LocalFsBackend empty(policy, "");
      assert(empty.Resolve("x", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      assert(empty.Resolve("./x", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      assert(empty.Resolve("~tilde", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      assert(empty.Resolve(".", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      // Not even when the process happens to be inside an allowed root.
      char *process_cwd = getcwd(0, 0);
      assert(process_cwd != 0);
      assert(chdir(root) == 0);
      assert(empty.Resolve("x", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      assert(empty.Resolve(".", true, &resolved).code == LFTP_API_ERR_POLICY_DENIED);
      assert(chdir(process_cwd) == 0);
      free(process_cwd);
      xstring want;
      join_path(want, root, "x");
      assert(empty.Resolve(want, true, &resolved).ok());
      assert(!strcmp(resolved, want));
      assert(empty.Resolve("~/x", true, &resolved).ok());
      assert(!strcmp(resolved, want));
      empty.GetLocation(&cwd, &home);
      assert(!cwd || !*cwd);
      assert(!strcmp(home, root));
   }
   assert(count_open_descriptors() == before);
   remove_all(base);
}

// What a listing does with an entry that cannot be inspected.
static void check_unreadable_entry(const ApiPolicy &policy, const char *root, const char *dir_name)
{
   LocalFsBackend be(policy, root);
   bool was_dir = false;
   xstring resolved;
   assert(be.Resolve(dir_name, true, &resolved).ok());
   assert(be.StartList(resolved, false, false, 0).ok());
   ApiStatus err;
   fs_poll_t r = run_poll(be, &err);
   if(r != FS_READY)
      (void)fprintf(stderr, "listing failed: %s\n", err.message.get());
   assert(r == FS_READY);
   FileSet *set = be.TakeList(&was_dir);
   assert(set && was_dir && set->count() == 2);
   for(int i = 0; i < set->count(); i++) {
      FileInfo *fi = (*set)[i];
      assert(!strcmp(fi->name, "a") || !strcmp(fi->name, "b"));
      // Only the name: neither a type nor a mode, no size, no date.
      assert(!fi->Has(FileInfo::TYPE) && !fi->Has(FileInfo::MODE));
      assert(!fi->Has(FileInfo::SIZE) && !fi->Has(FileInfo::DATE));
   }
   delete set;

   // The reason comes from listing the entry itself.
   xstring entry;
   join_path(entry, resolved, "a");
   assert(be.StartList(entry, true, false, 0).ok());
   assert(run_poll(be, &err) == FS_FAILED);
   assert(err.sys_errno == EACCES);
   assert(err.code == LFTP_API_ERR_POLICY_DENIED);
}

// A directory that can be read but not searched: readdir works and fstatat of
// every entry fails with EACCES. One such entry must not discard the listing.
static void test_local_listing_unreadable_entry()
{
   xstring base, root, ro, p;
   make_base(base);
   join_path(root, base, "root");
   join_path(ro, root, "ro");
   make_dir(root);
   make_dir(ro);
   join_path(p, ro, "a");
   make_file(p);
   join_path(p, ro, "b");
   make_file(p);
   // The test may have to run as another user: let it walk down to `ro`.
   assert(chmod(base, 0755) == 0);
   assert(chmod(root, 0755) == 0);
   assert(chmod(ro, 0444) == 0);

   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(root).ok());
   policy.Seal();

   if(getuid() == 0) {
      // root ignores the missing search permission: do it as nobody, in a child.
      pid_t pid = fork();
      assert(pid >= 0);
      if(pid == 0) {
         if(setgid(65534) != 0) {
            (void)fprintf(stderr, "unreadable entry: setgid failed, errno %d\n", errno);
            _exit(1);
         }
         if(setuid(65534) != 0) {
            (void)fprintf(stderr, "unreadable entry: setuid failed, errno %d\n", errno);
            _exit(1);
         }
         check_unreadable_entry(policy, root, "ro");
         _exit(0);
      }
      int status = 0;
      assert(waitpid(pid, &status, 0) == pid);
      assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
   } else {
      check_unreadable_entry(policy, root, "ro");
   }
   assert(chmod(ro, 0700) == 0);
   remove_all(base);
}

static void test_local_listing_is_batched()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   for(int i = 0; i < 600; i++) {
      xstring name;
      name.setf("f%03d", i);
      join_path(p, root, name);
      make_file(p);
   }
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(root).ok());
   policy.Seal();

   int before = count_open_descriptors();
   {
      LocalFsBackend be(policy, root);
      xstring resolved;
      assert(be.Resolve(".", true, &resolved).ok());
      assert(be.StartList(resolved, false, false, 0).ok());
      ApiStatus err;
      int polls = 0;
      assert(run_poll(be, &err, &polls) == FS_READY);
      assert(polls >= 3);
      bool was_dir = false;
      FileSet *set = be.TakeList(&was_dir);
      assert(set && was_dir && set->count() == 600);
      assert(set->FindByName("f000") && set->FindByName("f599"));
      delete set;

      // Abort after the first batch: nothing leaks, and nothing is left to take.
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(be.Poll(&err) == FS_PENDING);
      be.Abort();
      assert(be.TakeList(&was_dir) == 0);
      assert(be.Poll(&err) == FS_FAILED);
      // Starting again while a listing runs replaces it.
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(be.Poll(&err) == FS_PENDING);
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(run_poll(be, &err, &polls) == FS_READY);
      assert(polls >= 3);
      set = be.TakeList(&was_dir);
      assert(set && set->count() == 600);
      delete set;
   }
   assert(count_open_descriptors() == before);
   remove_all(base);
}

static pid_t swapper_pid = -1;

// An assertion that fails while the swapper runs must not leave it behind.
static void kill_swapper_on_abort(int sig)
{
   if(swapper_pid > 0)
      kill(swapper_pid, SIGKILL);
   (void)signal(sig, SIG_DFL);
   (void)raise(sig);
}

static double seconds_since(const struct timespec &t0)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return static_cast<double>(t.tv_sec - t0.tv_sec) + static_cast<double>(t.tv_nsec - t0.tv_nsec) / 1e9;
}

// Alternates `a` between a directory and a symlink with rename(). Only libc
// calls, then _exit. Ends by itself after three seconds or when its parent is
// gone, so a killed test leaves nothing running.
static void swapper_main(const char *a, const char *a_dir, const char *a_link, pid_t parent)
{
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   for(;;) {
      if(seconds_since(t0) > 3.0 || getppid() != parent)
         _exit(0);
      if(rename(a, a_dir) != 0 || rename(a_link, a) != 0)   // a is a symlink now
         _exit(1);
      if(rename(a, a_link) != 0 || rename(a_dir, a) != 0)   // a is a directory again
         _exit(1);
   }
}

static void swap_to_link(const xstring &a, const xstring &a_dir, const char *target)
{
   rename_to(a, a_dir);
   make_link(target, a);
}

static void swap_back(const xstring &a, const xstring &a_dir)
{
   remove_name(a);
   rename_to(a_dir, a);
}

static void test_local_listing_swap()
{
   xstring base, root, outside, a, a_dir, a_link, other, p, q;
   make_base(base);
   join_path(root, base, "root");
   join_path(outside, base, "outside");
   join_path(a, root, "a");
   join_path(a_dir, root, "a.d");
   join_path(a_link, root, "a.l");
   join_path(other, root, "other");
   make_dir(root);
   make_dir(outside);
   make_dir(a);
   make_dir(other);
   for(int i = 1; i <= 5; i++) {
      xstring name;
      name.setf("real%d", i);
      join_path(p, a, name);
      make_file(p);
   }
   join_path(p, outside, "sentinel");
   make_file(p);
   join_path(p, other, "other-file");
   make_file(p);
   // outside/q and root/p/q: a component in the middle of the path
   join_path(q, outside, "q");
   make_dir(q);
   join_path(p, q, "sentinel");
   make_file(p);
   xstring pdir, pq, pdir_moved;
   join_path(pdir, root, "p");
   join_path(pdir_moved, root, "p.d");
   join_path(pq, pdir, "q");
   make_dir(pdir);
   make_dir(pq);
   join_path(p, pq, "real1");
   make_file(p);
   make_link(outside, a_link);

   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(root).ok());
   policy.Seal();

   int before = count_open_descriptors();
   {
      LocalFsBackend be(policy, root);
      ApiStatus err;
      bool was_dir = false;

      // Control: nothing swapped.
      FileSet *set = list_path(be, "a", true, false, &was_dir);
      assert(was_dir && set->count() == 5 && set->FindByName("real3"));
      delete set;

      // The last component becomes a symlink to another directory, outside the
      // root and then inside it, after the path was checked and before the
      // first Poll.
      xstring resolved;
      assert(be.Resolve("a", true, &resolved).ok());
      assert(!strcmp(resolved, a));
      const char *const targets[] = { outside.get(), other.get() };
      for(size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
         assert(be.StartList(resolved, false, false, 0).ok());
         swap_to_link(a, a_dir, targets[i]);
         assert(run_poll(be, &err) == FS_FAILED);
         assert(err.code == LFTP_API_ERR_POLICY_DENIED);
         assert(be.TakeList(&was_dir) == 0);
         swap_back(a, a_dir);
      }

      // A component in the middle becomes a symlink.
      assert(be.Resolve("p/q", true, &resolved).ok());
      assert(!strcmp(resolved, pq));
      assert(be.StartList(resolved, false, false, 0).ok());
      swap_to_link(pdir, pdir_moved, outside);
      assert(run_poll(be, &err) == FS_FAILED);
      assert(err.code == LFTP_API_ERR_POLICY_DENIED);
      assert(be.TakeList(&was_dir) == 0);
      // Started after the swap: the same.
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(run_poll(be, &err) == FS_FAILED);
      assert(err.code == LFTP_API_ERR_POLICY_DENIED);
      swap_back(pdir, pdir_moved);

      // An `itself` listing of a leaf swapped for a symlink returns the link
      // and never looks at its target.
      assert(be.Resolve("a", false, &resolved).ok());
      assert(be.StartList(resolved, true, false, 0).ok());
      swap_to_link(a, a_dir, outside);
      assert(run_poll(be, &err) == FS_READY);
      set = be.TakeList(&was_dir);
      assert(set && set->count() == 1 && !was_dir);
      FileInfo *fi = set->FindByName("a");
      assert(fi && fi->filetype == FileInfo::SYMLINK && !strcmp(fi->symlink, outside));
      assert(!set->FindByName("sentinel"));
      delete set;
      swap_back(a, a_dir);

      // A forked process swaps `a` between a directory and a symlink to the
      // outside, as fast as it can, while listings run.
      assert(be.Resolve("a", true, &resolved).ok());
      void (*old_abort)(int) = signal(SIGABRT, kill_swapper_on_abort);
      const pid_t parent = getpid();
      pid_t pid = fork();
      assert(pid >= 0);
      if(pid == 0)
         swapper_main(a, a_dir, a_link, parent);
      swapper_pid = pid;

      long ok = 0, denied = 0, not_found = 0, other_errors = 0, bad = 0;
      struct timespec t0;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      while(seconds_since(t0) < 2.0) {
         if(!be.StartList(resolved, false, false, 0).ok()) {
            bad++;
            continue;
         }
         fs_poll_t r = run_poll(be, &err);
         if(r == FS_READY) {
            FileSet *got = be.TakeList(&was_dir);
            if(!got || !was_dir || got->count() != 5 || got->FindByName("sentinel"))
               bad++;
            else
               ok++;
            delete got;
         } else if(r == FS_FAILED) {
            if(err.code == LFTP_API_ERR_POLICY_DENIED)
               denied++;
            else if(err.code == LFTP_API_ERR_NOT_FOUND)
               not_found++;
            else
               other_errors++;
            if(be.TakeList(&was_dir) != 0)
               bad++;
         } else {
            bad++;
         }
      }
      kill(pid, SIGKILL);
      int status = 0;
      pid_t waited = waitpid(pid, &status, 0);
      swapper_pid = -1;
      (void)signal(SIGABRT, old_abort);
      (void)fprintf(stderr, "swap race: real=%ld symlink=%ld missing=%ld other=%ld bad=%ld\n",
         ok, denied, not_found, other_errors, bad);
      assert(waited == pid);
      // The swapper ran until our SIGKILL: it did not stop by itself, and a
      // failed rename() in it (exit code 1) is not mistaken for the end.
      assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
      assert(bad == 0);
      // The test has raced only if the listing met both states.
      assert(ok > 0);
      assert(denied > 0);
   }
   assert(count_open_descriptors() == before);
   remove_all(base);
}

// ---------------------------------------------------------------------------
// FilesystemService: the operation engine and `list` on file: sessions
// ---------------------------------------------------------------------------

static const char *S(const xstring_c &s)
{
   return s.get() ? s.get() : "";
}

// A policy confined to `root`, a file: session in it, and the service.
struct FsFixture {
   ApiPolicy policy;
   BookmarkAliasCacheService bm;
   SessionSlotService sessions;
   FilesystemService fs;
   xstring sid;

   explicit FsFixture(const char *root, long long context_cap = 0)
      : bm(policy), sessions(policy, bm),
        fs(policy, sessions, context_cap > 0 ? context_cap : FilesystemService::DefaultContextResultBytes())
   {
      assert(policy.ClearAllowedLocalDirs().ok());
      assert(policy.AddAllowedLocalDir(root).ok());
      policy.Seal();
      OpenFileSession(root, sid);
   }
   void OpenFileSession(const char *root, xstring &id)
   {
      xstring url;
      url.setf("file://%s", root);
      ApiSessionOpenParams p;
      p.url_or_host.set(url);
      ApiSessionInfo info;
      assert(sessions.OpenSession(p, &info).ok());
      id.set(S(info.session_id));
   }
};

static void fs_step(FilesystemService &fs)
{
   SMTask::Schedule();
   fs.TickOperations();
   SMTask::CollectGarbage();
}

// Steps until the operation leaves RUNNING (at most `limit` steps).
static ApiFsOperation wait_op(FilesystemService &fs, const char *op_id, int limit = 10000)
{
   ApiFsOperation op;
   for(int i = 0; i < limit; i++) {
      assert(fs.GetOperation(op_id, &op).ok());
      if(op.state != LFTP_API_FS_RUNNING)
         break;
      fs_step(fs);
   }
   assert(fs.GetOperation(op_id, &op).ok());
   return op;
}

static lftp_api_fs_list_params_t list_params(const char *path, bool itself = false)
{
   lftp_api_fs_list_params_t p;
   memset(&p, 0, sizeof(p));
   p.path = path;
   p.itself = itself ? 1 : 0;
   return p;
}

// Starts a list, waits for the end, and returns the record. The id is copied to op_id.
static ApiFsOperation run_list(FsFixture &f, const lftp_api_fs_list_params_t &p, xstring &op_id)
{
   ApiFsOperation started;
   ApiStatus st = f.fs.StartList(f.sid, p, &started);
   if(!st.ok())
      (void)fprintf(stderr, "StartList failed: %s\n", S(st.message));
   assert(st.ok());
   assert(started.state == LFTP_API_FS_RUNNING);
   assert(started.kind == LFTP_API_FS_LIST);
   op_id.set(S(started.op_id));
   return wait_op(f.fs, op_id);
}

// Function-local statics: clang-analyzer reports a false VirtualCall positive
// when a populated local xarray_p is destroyed.
static xarray_p<ApiFsEntry> &entry_scratch()
{
   static xarray_p<ApiFsEntry> list;
   list.truncate();
   return list;
}

static xarray_p<ApiFsItemError> &error_scratch()
{
   static xarray_p<ApiFsItemError> list;
   list.truncate();
   return list;
}

static xarray_p<ApiFsOperation> &operation_scratch()
{
   static xarray_p<ApiFsOperation> list;
   list.truncate();
   return list;
}

static xarray_p<ApiFsEntry> &fetch_entries(FsFixture &f, const char *op_id, long offset = 0, long max_count = 0)
{
   xarray_p<ApiFsEntry> &list = entry_scratch();
   ApiStatus st = f.fs.GetEntries(op_id, offset, max_count, list);
   assert(st.ok());
   return list;
}

static const ApiFsEntry *find_entry(xarray_p<ApiFsEntry> &list, const char *name)
{
   for(int i = 0; i < list.count(); i++) {
      if(!strcmp(S(list[i]->name), name))
         return list[i];
   }
   return 0;
}

static int held_operations(FsFixture &f)
{
   xarray_p<ApiFsOperation> &ops = operation_scratch();
   assert(f.fs.ListOperations(ops).ok());
   return ops.count();
}

static void add_files(const xstring &dir, int count, const char *prefix)
{
   for(int i = 0; i < count; i++) {
      xstring name, p;
      name.setf("%s%03d", prefix, i);
      join_path(p, dir, name);
      make_file(p);
   }
}

static void test_list_operation()
{
   xstring base, root, p, q;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "b");
   write_text(p, "hello");
   assert(chmod(p, 0640) == 0);
   join_path(p, root, "a");
   write_text(p, "");
   join_path(p, root, "dir");
   make_dir(p);
   join_path(p, root, "dir/inner");
   write_text(p, "xy");
   join_path(p, root, "link");
   make_link("dir", p);
   join_path(p, root, "fifo");
   assert(mkfifo(p, 0600) == 0);
   xstring outside;
   join_path(outside, base, "outside");
   make_dir(outside);
   join_path(q, outside, "sentinel");
   make_file(q);
   join_path(p, root, "out_link");
   make_link(outside, p);

   {
      FsFixture f(root);
      // The session's directory, sorted by name, paths joined to the (empty) operand.
      xstring id;
      ApiFsOperation done = run_list(f, list_params(0), id);
      assert(!strcmp(S(done.op_id), "f1") && !strcmp(id, "f1"));
      assert(!strcmp(S(done.session_id), f.sid));
      assert(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
      assert(done.entry_count == 6 && done.truncated == 0 && done.items_failed == 0);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      assert(list.count() == 6);
      static const char *const expected[] = { "a", "b", "dir", "fifo", "link", "out_link" };
      for(int i = 0; i < 6; i++) {
         assert(!strcmp(S(list[i]->name), expected[i]));
         assert(!strcmp(S(list[i]->path), expected[i]));
         assert(list[i]->operable && list[i]->depth == 0);
      }
      const ApiFsEntry *e = find_entry(list, "b");
      assert(e->type == LFTP_API_FS_TYPE_FILE && e->has_size && e->size == 5);
      assert(e->has_mtime && e->mtime > 1000000000 && e->has_mode && e->mode == 0640);
      assert(S(e->user)[0] != 0 && S(e->group)[0] != 0 && e->nlinks == 1);
      assert(find_entry(list, "dir")->type == LFTP_API_FS_TYPE_DIRECTORY);
      assert(find_entry(list, "fifo")->type == LFTP_API_FS_TYPE_OTHER);
      e = find_entry(list, "link");
      assert(e->type == LFTP_API_FS_TYPE_SYMLINK && !strcmp(S(e->link_target), "dir"));
      assert(find_entry(list, "a")->type == LFTP_API_FS_TYPE_FILE);

      // A directory: paths are joined to the operand, with or without a slash.
      done = run_list(f, list_params("dir"), id);
      assert(!strcmp(S(done.op_id), "f2") && done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      xarray_p<ApiFsEntry> &sub = fetch_entries(f, id);
      assert(!strcmp(S(sub[0]->name), "inner") && !strcmp(S(sub[0]->path), "dir/inner"));
      done = run_list(f, list_params("dir//"), id);
      assert(done.state == LFTP_API_FS_DONE);
      assert(!strcmp(S(fetch_entries(f, id)[0]->path), "dir/inner"));
      // A symlink to a directory is followed; the entries are named below the operand.
      done = run_list(f, list_params("link"), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      assert(!strcmp(S(fetch_entries(f, id)[0]->path), "link/inner"));
      // Itself: the link, not its target.
      done = run_list(f, list_params("link", true), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      e = fetch_entries(f, id)[0];
      assert(e->type == LFTP_API_FS_TYPE_SYMLINK && !strcmp(S(e->name), "link") && !strcmp(S(e->path), "link"));

      // A file path returns one entry.
      done = run_list(f, list_params("b"), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      e = fetch_entries(f, id)[0];
      assert(!strcmp(S(e->name), "b") && !strcmp(S(e->path), "b") && e->size == 5);

      // A missing path fails.
      done = run_list(f, list_params("nope"), id);
      assert(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
      assert(S(done.error_message)[0] != 0 && done.entry_count == 0);

      // A path outside the policy, a bad operand, a bad session: refused before
      // anything starts, and no operation exists afterwards.
      const int held = held_operations(f);
      ApiFsOperation none;
      assert(f.fs.StartList(f.sid, list_params("/etc"), &none).code == LFTP_API_ERR_POLICY_DENIED);
      assert(S(none.op_id)[0] == 0);
      assert(f.fs.StartList(f.sid, list_params("out_link"), &none).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartList(f.sid, list_params("dir/../.."), &none).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartList(f.sid, list_params("ftp://host/x"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartList(f.sid, list_params("bm:name"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartList("s999", list_params(0), &none).code == LFTP_API_ERR_NOT_FOUND);
      assert(f.fs.StartList(0, list_params(0), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(held_operations(f) == held);

      // Ids are never reused, and a refused start does not use one.
      assert(f.fs.ReleaseOperation("f1").ok());
      done = run_list(f, list_params(0), id);
      assert(!strcmp(S(done.op_id), "f8"));

      // A remote session starts an operation of its own (api-fs-remote lists through
      // it); here it is cancelled before it reaches a server, and a bad operand
      // is still refused first.
      ApiSessionOpenParams rp;
      rp.url_or_host.set("ftp://127.0.0.1:1/");
      ApiSessionInfo ri;
      assert(f.sessions.OpenSession(rp, &ri).ok());
      assert(f.fs.StartList(ri.session_id, list_params("a\nb"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartList(ri.session_id, list_params(0), &none).ok());
      assert(f.fs.CancelOperation(none.op_id).ok());
      assert(f.fs.ReleaseOperation(none.op_id).ok());
      assert(f.sessions.CloseSession(ri.session_id, true).ok());
      f.fs.ReleaseSession(ri.session_id, true);

      // The record that is returned may be the one the arguments come from.
      ApiFsOperation again;
      assert(f.fs.StartList(f.sid, list_params(0), &again).ok());
      assert(wait_op(f.fs, S(again.op_id)).state == LFTP_API_FS_DONE);
      assert(f.fs.StartList(again.session_id.get(), list_params(0), &again).ok());
      assert(!strcmp(S(again.session_id), f.sid) && again.state == LFTP_API_FS_RUNNING);
      assert(wait_op(f.fs, S(again.op_id)).state == LFTP_API_FS_DONE);

      // The directory of the session itself: an empty path names it by ".".
      done = run_list(f, list_params(0, true), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      e = fetch_entries(f, id)[0];
      assert(!strcmp(S(e->name), "root") && e->operable && !strcmp(S(e->path), ".") && e->type == LFTP_API_FS_TYPE_DIRECTORY);
   }
   remove_all(base);
}

// A root of the policy has no parent inside the roots: listed itself by its
// absolute path, its entry is still an operand. ("/" cannot be a root.)
static void test_list_itself_of_root()
{
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   ApiPolicy whole;
   assert(whole.AddAllowedLocalDir("/").code == LFTP_API_ERR_INVALID_ARGUMENT);
   {
      FsFixture f(root);
      xstring id;
      ApiFsOperation done = run_list(f, list_params(root, true), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      const ApiFsEntry *e = fetch_entries(f, id)[0];
      assert(!strcmp(S(e->name), "root") && e->operable && !strcmp(S(e->path), root));
      assert(e->type == LFTP_API_FS_TYPE_DIRECTORY && e->has_mode);
   }
   remove_all(base);
}

struct SeenEntry {
   xstring path, name;
   lftp_api_fs_type_t type;
   SeenEntry() : type(LFTP_API_FS_TYPE_UNKNOWN) {}
};

static void test_listed_path_is_a_valid_operand()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   static const char *const names[] = { "plain", "~tilde", "-dash", "a\nb", "sp ace", "%41", "~", "ftp:odd" };
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
      join_path(p, root, names[i]);
      write_text(p, "x");
   }
   join_path(p, root, "dir");
   make_dir(p);
   join_path(p, root, "dir/~in");
   write_text(p, "x");
   join_path(p, root, "dir/-in");
   make_dir(p);
   join_path(p, root, "link");
   make_link("dir", p);
   {
      FsFixture f(root);
      static const char *const where[] = { "", ".", "./", "dir", "dir/", "./dir" };
      for(size_t w = 0; w < sizeof(where) / sizeof(where[0]); w++) {
         xstring id;
         ApiFsOperation done = run_list(f, list_params(where[w][0] ? where[w] : 0), id);
         assert(done.state == LFTP_API_FS_DONE);
         SeenEntry seen[32];
         int n = 0;
         {
            xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
            assert(list.count() >= 2 && list.count() < 32);
            for(; n < list.count(); n++) {
               assert(list[n]->operable && S(list[n]->path)[0] != 0);
               seen[n].path.set(S(list[n]->path));
               seen[n].name.set(S(list[n]->name));
               seen[n].type = list[n]->type;
            }
         }
         assert(f.fs.ReleaseOperation(id).ok());
         for(int i = 0; i < n; i++) {
            // The path is a usable operand: listing it by itself gives the same entry.
            xstring id2;
            ApiFsOperation again = run_list(f, list_params(seen[i].path, true), id2);
            if(again.state != LFTP_API_FS_DONE)
               (void)fprintf(stderr, "itself of '%s' failed: %s\n", seen[i].path.get(), S(again.error_message));
            assert(again.state == LFTP_API_FS_DONE && again.entry_count == 1);
            xarray_p<ApiFsEntry> &one = fetch_entries(f, id2);
            assert(!strcmp(S(one[0]->name), seen[i].name) && one[0]->type == seen[i].type);
            assert(f.fs.ReleaseOperation(id2).ok());
         }
      }
      // The awkward names, and the operand that keeps each of them from being read as something else.
      xstring id;
      ApiFsOperation done = run_list(f, list_params(0), id);
      assert(done.state == LFTP_API_FS_DONE);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      assert(find_entry(list, "~tilde") && !strcmp(S(find_entry(list, "~tilde")->path), "./~tilde"));
      assert(find_entry(list, "-dash") && !strcmp(S(find_entry(list, "-dash")->path), "-dash"));
      assert(find_entry(list, "a\nb") && !strcmp(S(find_entry(list, "a\nb")->path), "a\nb"));
      assert(find_entry(list, "~") && !strcmp(S(find_entry(list, "~")->path), "./~"));
      done = run_list(f, list_params("dir"), id);
      xarray_p<ApiFsEntry> &inner = fetch_entries(f, id);
      assert(find_entry(inner, "~in") && !strcmp(S(find_entry(inner, "~in")->path), "dir/~in"));
   }
   remove_all(base);
}

static void test_list_limits()
{
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, 20, "f");
   {
      FsFixture f(root);
      xstring id;
      lftp_api_fs_list_params_t lp = list_params(0);
      lp.limits.max_entries = 5;
      ApiFsOperation done = run_list(f, lp, id);
      assert(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
      assert(done.entry_count == 5 && done.truncated == LFTP_API_FS_TRUNC_ENTRIES);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      // The first entries the scan read, in name order: not necessarily f000..f004.
      assert(list.count() == 5);
      for(int i = 0; i < 5; i++) {
         assert(S(list[i]->name)[0] == 'f');
         assert(i == 0 || strcmp(S(list[i - 1]->name), S(list[i]->name)) < 0);
      }

      // Exactly as many as there are: not truncated.
      lp.limits.max_entries = 20;
      done = run_list(f, lp, id);
      assert(done.entry_count == 20 && done.truncated == 0);

      // Result memory.
      lp = list_params(0);
      lp.limits.max_result_bytes = 200;
      done = run_list(f, lp, id);
      assert(done.state == LFTP_API_FS_DONE);
      assert((done.truncated & LFTP_API_FS_TRUNC_MEMORY) && done.entry_count < 20);
      assert(fetch_entries(f, id).count() == done.entry_count);
      lp.limits.max_result_bytes = 1000000;
      done = run_list(f, lp, id);
      assert(done.entry_count == 20 && done.truncated == 0);

      // The values themselves: nothing starts for a bad one.
      ApiFsOperation none;
      const int held = held_operations(f);
      lp = list_params(0);
      lp.limits.max_entries = -1;
      assert(f.fs.StartList(f.sid, lp, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      lp.limits.max_entries = 1000001;
      assert(f.fs.StartList(f.sid, lp, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      lp = list_params(0);
      lp.limits.depth_cap = -1;
      assert(f.fs.StartList(f.sid, lp, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      lp.limits.depth_cap = 257;
      assert(f.fs.StartList(f.sid, lp, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      lp = list_params(0);
      lp.limits.max_result_bytes = -1;
      assert(f.fs.StartList(f.sid, lp, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      lp.limits.max_result_bytes = 64LL * 1024 * 1024 + 1;
      assert(f.fs.StartList(f.sid, lp, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      lp = list_params(0);
      lp.limits.timeout_ms = -1;
      assert(f.fs.StartList(f.sid, lp, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      lp.limits.timeout_ms = 86400001;
      assert(f.fs.StartList(f.sid, lp, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(held_operations(f) == held);
      // The maxima themselves are allowed.
      lp = list_params(0);
      lp.limits.max_entries = 1000000;
      lp.limits.depth_cap = 256;
      lp.limits.max_result_bytes = 64LL * 1024 * 1024;
      lp.limits.timeout_ms = 86400000;
      done = run_list(f, lp, id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 20);

      // Paging through GetEntries.
      assert(fetch_entries(f, id, 15, 10).count() == 5);
      assert(!strcmp(S(fetch_entries(f, id, 15, 2)[0]->name), "f015"));
      assert(fetch_entries(f, id, 20, 10).count() == 0);
      assert(fetch_entries(f, id, 5000, 0).count() == 0);
      assert(fetch_entries(f, id, 0, 0).count() == 20);
      xarray_p<ApiFsEntry> &bad = entry_scratch();
      assert(f.fs.GetEntries(id, -1, 0, bad).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.GetEntries(id, 0, -1, bad).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.GetEntries("f9999", 0, 0, bad).code == LFTP_API_ERR_NOT_FOUND);
   }
   remove_all(base);
}

// The memory of all the operations of one context is bounded too.
static void test_context_result_memory()
{
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, 200, "f");
   {
      FsFixture f(root, 20000);
      xstring id;
      ApiFsOperation done = run_list(f, list_params(0), id);
      assert(done.state == LFTP_API_FS_DONE);
      assert((done.truncated & LFTP_API_FS_TRUNC_MEMORY) && done.entry_count > 10 && done.entry_count < 200);
      ApiFsOperation none;
      assert(f.fs.StartList(f.sid, list_params(0), &none).code == LFTP_API_ERR_RATE_LIMITED);
      // Releasing the result gives the memory back.
      assert(f.fs.ReleaseOperation(id).ok());
      done = run_list(f, list_params(0), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count > 10);
   }
   remove_all(base);
}

static void test_operation_lifecycle()
{
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, 4, "f");
   {
      FsFixture f(root);
      ApiFsOperation op;
      assert(f.fs.StartList(f.sid, list_params(0), &op).ok());
      xstring id;
      id.set(S(op.op_id));
      assert(op.state == LFTP_API_FS_RUNNING);
      // Releasing a running operation is a conflict; so is cancelling twice.
      assert(f.fs.ReleaseOperation(id).code == LFTP_API_ERR_CONFLICT);
      assert(f.fs.CancelOperation(id).ok());
      assert(f.fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      assert(f.fs.CancelOperation(id).code == LFTP_API_ERR_CONFLICT);
      // A terminal state never changes.
      fs_step(f.fs);
      fs_step(f.fs);
      assert(f.fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED && op.entry_count == 0);
      assert(f.fs.ReleaseOperation(id).ok());
      assert(f.fs.GetOperation(id, &op).code == LFTP_API_ERR_NOT_FOUND);
      xarray_p<ApiFsEntry> &entries = entry_scratch();
      assert(f.fs.GetEntries(id, 0, 0, entries).code == LFTP_API_ERR_NOT_FOUND);
      xarray_p<ApiFsItemError> &errors = error_scratch();
      assert(f.fs.GetItemErrors(id, errors).code == LFTP_API_ERR_NOT_FOUND);
      assert(f.fs.CancelOperation(id).code == LFTP_API_ERR_NOT_FOUND);
      assert(f.fs.ReleaseOperation(id).code == LFTP_API_ERR_NOT_FOUND);
      assert(f.fs.GetOperation("", &op).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.GetOperation(id, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

      // At most 16 run at once; a cancelled one makes room.
      xstring ids[16];
      for(int i = 0; i < 16; i++) {
         assert(f.fs.StartList(f.sid, list_params(0), &op).ok());
         ids[i].set(S(op.op_id));
      }
      assert(f.fs.StartList(f.sid, list_params(0), &op).code == LFTP_API_ERR_RATE_LIMITED);
      assert(f.fs.CancelOperation(ids[0]).ok());
      assert(f.fs.ReleaseOperation(ids[0]).ok());
      assert(f.fs.StartList(f.sid, list_params(0), &op).ok());
      ids[0].set(S(op.op_id));
      for(int i = 0; i < 16; i++)
         assert(wait_op(f.fs, ids[i]).state == LFTP_API_FS_DONE);

      // At most 64 are held, finished or not.
      int held = 16;
      while(held < 64) {
         for(int i = 0; i < 16; i++) {
            assert(f.fs.StartList(f.sid, list_params(0), &op).ok());
            ids[i].set(S(op.op_id));
            held++;
         }
         for(int i = 0; i < 16; i++)
            assert(wait_op(f.fs, ids[i]).state == LFTP_API_FS_DONE);
      }
      assert(held == 64 && held_operations(f) == 64);
      assert(f.fs.StartList(f.sid, list_params(0), &op).code == LFTP_API_ERR_RATE_LIMITED);
      assert(f.fs.ReleaseOperation(ids[3]).ok());
      assert(f.fs.StartList(f.sid, list_params(0), &op).ok());
      xstring last;
      last.set(S(op.op_id));
      assert(wait_op(f.fs, last).state == LFTP_API_FS_DONE);
   }
   remove_all(base);
}

static void test_operation_timeout()
{
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, 10, "f");
   {
      FsFixture f(root);
      ApiFsOperation op;
      lftp_api_fs_list_params_t lp = list_params(0);
      lp.limits.timeout_ms = 1;
      assert(f.fs.StartList(f.sid, lp, &op).ok());
      xstring id;
      id.set(S(op.op_id));
      struct timespec delay = { 0, 5L * 1000 * 1000 };
      nanosleep(&delay, 0);
      fs_step(f.fs);
      assert(f.fs.GetOperation(id, &op).ok());
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT);
      assert(S(op.error_message)[0] != 0);
      // Later steps do not change it.
      fs_step(f.fs);
      assert(f.fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_FAILED);
      assert(f.fs.CancelOperation(id).code == LFTP_API_ERR_CONFLICT);
      assert(f.fs.ReleaseOperation(id).ok());

      // The results already received stay when the time runs out. The time is
      // synthetic: the operation is driven directly and asked at a chosen time,
      // so the outcome does not depend on how fast the machine is.
      add_files(root, 600, "g");
      lftp_api_fs_limits_t none;
      memset(&none, 0, sizeof(none));
      FsLimits lim;
      assert(fs_resolve_limits(none, &lim).ok());
      long long ctx = 0;
      LocalFsBackend *be = new LocalFsBackend(f.policy, root);
      xstring resolved;
      assert(be->Resolve(".", true, &resolved).ok());
      {
         FsListOperation direct(be, "t1", "s1", lim, &ctx, 1LL << 30);
         assert(direct.Begin("", resolved, false, false, false).ok());
         long partial = 0;
         for(int i = 0; i < 1000 && partial == 0; i++) {
            direct.Tick();
            partial = direct.Info().entry_count;
         }
         assert(direct.IsRunning() && partial > 0 && partial < 600);
         assert(!direct.CheckTimeout(fs_monotonic_ms()));   // minutes remain
         assert(direct.IsRunning());
         assert(direct.CheckTimeout(fs_monotonic_ms() + lim.timeout_ms + 1000));
         assert(direct.Info().state == LFTP_API_FS_FAILED && direct.Info().error_code == LFTP_API_ERR_TIMEOUT);
         assert(direct.Info().entry_count == partial && direct.EntryCount() == partial);
         assert(!direct.CheckTimeout(fs_monotonic_ms() + 2 * lim.timeout_ms));   // once only
      }
      assert(ctx == 0);
   }
   remove_all(base);
}

// What happens to a running list when its session or the service goes away.
static void test_session_events()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "old");
   make_dir(p);
   join_path(p, root, "new");
   make_dir(p);
   add_files(root, 3, "x");
   join_path(p, root, "old/in_old");
   make_file(p);
   join_path(p, root, "new/in_new");
   make_file(p);
   const int fds = count_open_descriptors();
   {
      FsFixture f(root);
      ApiFsOperation op;

      // Closing the session does not touch an operation: it owns what it needs.
      assert(f.fs.StartList(f.sid, list_params(0), &op).ok());
      xstring id;
      id.set(S(op.op_id));
      xstring closed_sid;
      closed_sid.set(f.sid);
      assert(f.sessions.CloseSession(closed_sid, true).ok());
      op = wait_op(f.fs, id);
      assert(op.state == LFTP_API_FS_DONE && op.entry_count == 5);
      // ReleaseSession of an unknown or closed session is harmless.
      f.fs.ReleaseSession(closed_sid, true);
      f.fs.ReleaseSession("s999", true);
      f.fs.ReleaseSession(0, true);

      // The owner of a closed session releases it with cancel_running: what is
      // still running is cancelled, the connection (if any) is dropped.
      xstring s4;
      f.OpenFileSession(root, s4);
      assert(f.fs.StartList(s4, list_params(0), &op).ok());
      xstring orphan;
      orphan.set(S(op.op_id));
      assert(f.sessions.CloseSession(s4, true).ok());
      f.fs.ReleaseSession(s4, true);
      assert(f.fs.GetOperation(orphan, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      fs_step(f.fs);
      assert(f.fs.GetOperation(orphan, &op).ok() && op.state == LFTP_API_FS_CANCELLED);

      // ReleaseSession with cancel_running cancels what still runs, of that session only.
      xstring s2, s3;
      f.OpenFileSession(root, s2);
      f.OpenFileSession(root, s3);
      assert(f.fs.StartList(s2, list_params(0), &op).ok());
      xstring running, running2, other;
      running.set(S(op.op_id));
      assert(f.fs.StartList(s2, list_params(0), &op).ok());
      running2.set(S(op.op_id));
      assert(f.fs.StartList(s3, list_params(0), &op).ok());
      other.set(S(op.op_id));
      f.fs.ReleaseSession(s2, false);   // without cancel_running: nothing changes
      assert(f.fs.GetOperation(running, &op).ok() && op.state == LFTP_API_FS_RUNNING);
      f.fs.ReleaseSession(s2, true);
      assert(f.fs.GetOperation(running, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      assert(f.fs.GetOperation(running2, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      assert(f.fs.GetOperation(other, &op).ok() && op.state == LFTP_API_FS_RUNNING);
      assert(wait_op(f.fs, other).state == LFTP_API_FS_DONE);
      assert(f.fs.GetOperation(running, &op).ok() && op.state == LFTP_API_FS_CANCELLED);

      // A change of the session's directory does not reach a running operation.
      ApiSessionInfo info;
      assert(f.sessions.ChangeRemoteDir(s3, "old", false, &info).ok());
      assert(f.fs.StartList(s3, list_params(0), &op).ok());
      xstring in_old, in_new;
      in_old.set(S(op.op_id));
      xstring new_dir;
      join_path(new_dir, root, "new");
      assert(f.sessions.ChangeRemoteDir(s3, new_dir, false, &info).ok());
      assert(f.fs.StartList(s3, list_params(0), &op).ok());
      in_new.set(S(op.op_id));
      assert(f.sessions.ChangeRemoteDir(s3, root, false, &info).ok());
      op = wait_op(f.fs, in_old);
      assert(op.state == LFTP_API_FS_DONE && op.entry_count == 1);
      assert(!strcmp(S(fetch_entries(f, in_old)[0]->name), "in_old"));
      op = wait_op(f.fs, in_new);
      assert(op.state == LFTP_API_FS_DONE && op.entry_count == 1);
      assert(!strcmp(S(fetch_entries(f, in_new)[0]->name), "in_new"));
   }
   SMTask::CollectGarbage();
   assert(count_open_descriptors() == fds);

   // Destroying the service with operations that have not started, and with one
   // in the middle of a large directory (an open descriptor), frees everything.
   xstring big;
   join_path(big, root, "big");
   make_dir(big);
   add_files(big, 600, "f");
   {
      FsFixture f(root);
      ApiFsOperation op;
      assert(f.fs.StartList(f.sid, list_params(0), &op).ok());
      assert(f.fs.StartList(f.sid, list_params("big"), &op).ok());
      assert(f.fs.StartList(f.sid, list_params("big"), &op).ok());
      xstring mid;
      mid.set(S(op.op_id));
      fs_step(f.fs);
      assert(f.fs.GetOperation(mid, &op).ok() && op.state == LFTP_API_FS_RUNNING);
      assert(count_open_descriptors() > fds);   // the listing holds its directory
   }
   SMTask::CollectGarbage();
   assert(count_open_descriptors() == fds);
   remove_all(base);
}

// A directory swapped for a symlink between start and the first tick is
// refused: the walk starts again from the root and never follows the link.
static void test_list_walks_again_at_tick()
{
   xstring base, root, p, q;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "sub");
   make_dir(p);
   join_path(q, p, "inside");
   make_file(q);
   join_path(p, base, "outside");
   make_dir(p);
   join_path(q, p, "sentinel");
   make_file(q);
   {
      FsFixture f(root);
      ApiFsOperation op;
      assert(f.fs.StartList(f.sid, list_params("sub"), &op).ok());
      xstring id;
      id.set(S(op.op_id));
      xstring sub, sub_moved, outside;
      join_path(sub, root, "sub");
      join_path(sub_moved, root, "sub.moved");
      join_path(outside, base, "outside");
      rename_to(sub, sub_moved);
      make_link(outside, sub);
      op = wait_op(f.fs, id);
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_POLICY_DENIED);
      assert(op.entry_count == 0);
      assert(fetch_entries(f, id).count() == 0);
      assert(strstr(S(op.error_message), "sentinel") == 0);
   }
   remove_all(base);
}

// An entry whose attributes cannot be read stays in the result as UNKNOWN, with
// one item error that says why. The operation still ends DONE.
static void check_service_unreadable_entry(const char *root, int files)
{
   FsFixture f(root);
   xstring id;
   ApiFsOperation done = run_list(f, list_params("ro"), id);
   assert(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   assert(done.entry_count == files && done.items_failed == files && done.items_ok == 0);
   xarray_p<ApiFsEntry> &list = fetch_entries(f, id, 0, 10000);
   assert(list.count() == files);
   for(int i = 0; i < files; i++) {
      assert(list[i]->type == LFTP_API_FS_TYPE_UNKNOWN && list[i]->operable);
      assert(!list[i]->has_size && !list[i]->has_mtime && !list[i]->has_mode);
   }
   xarray_p<ApiFsItemError> &errors = error_scratch();
   assert(f.fs.GetItemErrors(id, errors).ok());
   // Only the first 1000 are kept; counting goes on.
   const int kept = files < 1000 ? files : 1000;
   assert(errors.count() == kept);
   if(files == 2)
      assert(!strcmp(S(errors[0]->path), "ro/a") && !strcmp(S(errors[1]->path), "ro/b"));
   for(int i = 0; i < kept; i++) {
      assert(errors[i]->code == LFTP_API_ERR_POLICY_DENIED && errors[i]->sys_errno == EACCES);
      assert(S(errors[i]->message)[0] != 0);
   }
}

// A directory that can be read but not searched. As root the check runs in a
// child that has become nobody.
static void test_list_unreadable_entries()
{
   static const int counts[] = { 2, 1100 };
   for(size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); c++) {
      xstring base, root, ro, p;
      make_base(base);
      join_path(root, base, "root");
      join_path(ro, root, "ro");
      make_dir(root);
      make_dir(ro);
      if(counts[c] == 2) {
         join_path(p, ro, "a");
         make_file(p);
         join_path(p, ro, "b");
         make_file(p);
      } else {
         add_files(ro, counts[c], "u");
      }
      assert(chmod(base, 0755) == 0);
      assert(chmod(root, 0755) == 0);
      assert(chmod(ro, 0444) == 0);
      if(getuid() == 0) {
         pid_t pid = fork();
         assert(pid >= 0);
         if(pid == 0) {
            if(setgid(65534) != 0 || setuid(65534) != 0) {
               (void)fprintf(stderr, "unreadable entry: cannot become nobody, errno %d\n", errno);
               _exit(1);
            }
            check_service_unreadable_entry(root, counts[c]);
            _exit(0);
         }
         int status = 0;
         assert(waitpid(pid, &status, 0) == pid);
         assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
      } else {
         check_service_unreadable_entry(root, counts[c]);
      }
      assert(chmod(ro, 0700) == 0);
      remove_all(base);
   }
}

// ---------------------------------------------------------------------------
// Bounded scans
// ---------------------------------------------------------------------------

// The backend stops reading once it holds more than the limit.
static void test_local_scan_limit()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, 600, "f");
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(root).ok());
   policy.Seal();

   const int before = count_open_descriptors();
   {
      LocalFsBackend be(policy, root);
      xstring resolved;
      assert(be.Resolve(".", true, &resolved).ok());
      ApiStatus err;
      int polls = 0;
      bool was_dir = false;

      // Entries: max_entries + 1 are read, in the first poll and no more.
      be.SetScanLimit(10, 0, 0);
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(run_poll(be, &err, &polls) == FS_READY && polls == 1);
      FileSet *set = be.TakeList(&was_dir);
      assert(set && was_dir && set->count() == 11);
      delete set;
      assert(count_open_descriptors() == before);   // the directory is closed at once

      // The limit applies to one StartList only.
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(run_poll(be, &err, &polls) == FS_READY && polls >= 3);
      set = be.TakeList(&was_dir);
      assert(set && set->count() == 600);
      delete set;

      // Exactly as many as the limit: everything, and nothing to stop for.
      be.SetScanLimit(600, 0, 0);
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(run_poll(be, &err, &polls) == FS_READY);
      set = be.TakeList(&was_dir);
      assert(set && set->count() == 600);
      delete set;

      // Bytes: 100 plus twice "f000" and its terminator, 110 an entry; the 10th passes 1000.
      be.SetScanLimit(0, 1000, 100);
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(run_poll(be, &err, &polls) == FS_READY && polls == 1);
      set = be.TakeList(&was_dir);
      assert(set && set->count() == 10);
      delete set;
      assert(count_open_descriptors() == before);

      // Both: the one reached first.
      be.SetScanLimit(3, 1000, 100);
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(run_poll(be, &err, &polls) == FS_READY);
      set = be.TakeList(&was_dir);
      assert(set && set->count() == 4);
      delete set;

      // A limit does not touch a listing of one path.
      be.SetScanLimit(1, 1, 1);
      assert(be.StartList(resolved, true, false, 0).ok());
      assert(run_poll(be, &err, &polls) == FS_READY);
      set = be.TakeList(&was_dir);
      assert(set && set->count() == 1);
      delete set;
   }
   assert(count_open_descriptors() == before);
   remove_all(base);
}

// Steps until the operation leaves RUNNING.
static int steps_to_finish(FsFixture &f, const char *op_id)
{
   int n = 0;
   ApiFsOperation op;
   for(;;) {
      assert(f.fs.GetOperation(op_id, &op).ok());
      if(op.state != LFTP_API_FS_RUNNING)
         return n;
      fs_step(f.fs);
      n++;
      assert(n < 10000);
   }
}

// A limit stops the scan of a large directory; it does not read all of it first.
static void test_list_scan_is_bounded()
{
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, 3000, "f");
   {
      FsFixture f(root);
      ApiFsOperation op;
      lftp_api_fs_list_params_t lp = list_params(0);
      lp.limits.max_entries = 5;
      assert(f.fs.StartList(f.sid, lp, &op).ok());
      xstring id;
      id.set(S(op.op_id));
      assert(steps_to_finish(f, id) <= 4);   // 3000 entries take 12 steps to read
      assert(f.fs.GetOperation(id, &op).ok());
      assert(op.state == LFTP_API_FS_DONE && op.entry_count == 5 && op.truncated == LFTP_API_FS_TRUNC_ENTRIES);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      assert(list.count() == 5);
      for(int i = 1; i < 5; i++)
         assert(strcmp(S(list[i - 1]->name), S(list[i]->name)) < 0);

      lp = list_params(0);
      lp.limits.max_result_bytes = 3000;
      assert(f.fs.StartList(f.sid, lp, &op).ok());
      id.set(S(op.op_id));
      assert(steps_to_finish(f, id) <= 4);
      assert(f.fs.GetOperation(id, &op).ok());
      assert(op.state == LFTP_API_FS_DONE && (op.truncated & LFTP_API_FS_TRUNC_MEMORY));
      assert(op.entry_count > 0 && op.entry_count < 100);
      assert(fetch_entries(f, id).count() == op.entry_count);
   }
   remove_all(base);
}

// A backend that answers from memory: a first list of the given names, then
// one-entry lists for the entries that are looked into again.
class FakeBackend : public FsBackend {
public:
   enum later_t { LATER_FAILS_TO_START, LATER_GIVES_ATTRIBUTES };
   bool local;
   later_t later;
   xstring start_name;       // the first list holds this one entry (typed as a directory) when set
   int starts;
   FakeBackend(bool is_local, later_t l) : local(is_local), later(l), starts(0) {}
   bool IsLocal() const { return local; }
   ApiStatus Resolve(const char *, bool, xstring *) { return ApiStatus::Ok(); }
   ApiStatus StartList(const char *, bool, bool, unsigned)
   {
      starts++;
      if(starts > 1 && later == LATER_FAILS_TO_START)
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "denied", "path");
      return ApiStatus::Ok();
   }
   ApiStatus StartRead(const char *, long long) { return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no"); }
   ApiStatus StartMutation(const FsMutation &) { return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no"); }
   fs_poll_t Poll(ApiStatus *) { return FS_READY; }
   FileSet *TakeList(bool *was_directory)
   {
      FileSet *set = new FileSet;
      if(was_directory)
         *was_directory = starts == 1;
      if(starts > 1) {
         FileInfo *fi = new FileInfo("a");
         fi->SetType(FileInfo::NORMAL);
         fi->SetSize(7);
         fi->SetUser("someone-with-a-long-name");
         set->Add(fi);
      } else if(start_name.length() > 0) {
         FileInfo *fi = new FileInfo(start_name);
         fi->SetType(FileInfo::DIRECTORY);
         set->Add(fi);
      } else {
         set->Add(new FileInfo("a"));   // neither type nor mode: looked into again
      }
      return set;
   }
   int Read(char *, int, bool *) { return -1; }
   void Abort() {}
   void GetLocation(xstring_c *cwd, xstring_c *home) const
   {
      if(cwd)
         cwd->set("/");
      if(home)
         home->set("");
   }
};

static FsLimits default_limits(long long max_result_bytes)
{
   lftp_api_fs_limits_t asked;
   memset(&asked, 0, sizeof(asked));
   asked.max_result_bytes = max_result_bytes;
   FsLimits lim;
   assert(fs_resolve_limits(asked, &lim).ok());
   return lim;
}

static void tick_to_end(FsListOperation &op)
{
   for(int i = 0; i < 20 && op.IsRunning(); i++)
      op.Tick();
   assert(!op.IsRunning());
}

// The entry of `itself` is the start entry: it keeps any name, and it is an operand.
static void test_start_entry_of_itself()
{
   static const char *const names[] = { ".", "..", "/", "a b", "x" };
   static const char *const operands[] = { "", ".", "/", "dir/sub/", "dir" };
   static const char *const paths[] = { ".", ".", "/", "dir/sub", "dir" };
   for(int local = 0; local < 2; local++) {
      for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
         FakeBackend *be = new FakeBackend(local != 0, FakeBackend::LATER_FAILS_TO_START);
         be->start_name.set(names[i]);
         long long ctx = 0;
         FsListOperation op(be, "t1", "s1", default_limits(0), &ctx, 1LL << 30);
         assert(op.Begin(operands[i], "/x", true, false, false).ok());
         tick_to_end(op);
         if(op.Info().state != LFTP_API_FS_DONE || op.EntryCount() != 1)
            (void)fprintf(stderr, "itself '%s': state %d, %d entries\n", names[i], op.Info().state, op.EntryCount());
         assert(op.Info().state == LFTP_API_FS_DONE && op.EntryCount() == 1);
         if(op.EntryCount() < 1)
            continue;
         const ApiFsEntry *e = op.EntryAt(0);
         assert(!strcmp(S(e->name), names[i]) && e->operable && !strcmp(S(e->path), paths[i]));
      }
   }
   // Not by itself: the dot entries of a directory are still dropped.
   FakeBackend *be = new FakeBackend(true, FakeBackend::LATER_FAILS_TO_START);
   be->start_name.set(".");
   long long ctx = 0;
   FsListOperation op(be, "t2", "s1", default_limits(0), &ctx, 1LL << 30);
   assert(op.Begin("", "/x", false, false, false).ok());
   tick_to_end(op);
   assert(op.Info().state == LFTP_API_FS_DONE && op.EntryCount() == 0);
}

// What an entry that is looked into again costs is charged like the rest.
static void test_memory_limit_for_inspection()
{
   static const FakeBackend::later_t kinds[] = { FakeBackend::LATER_FAILS_TO_START, FakeBackend::LATER_GIVES_ATTRIBUTES };
   for(size_t k = 0; k < 2; k++) {
      // The smallest limit that holds the entry: whatever comes after does not fit.
      long long limit = 0;
      for(long long l = static_cast<long long>(sizeof(ApiFsEntry)); l < static_cast<long long>(sizeof(ApiFsEntry)) + 64; l++) {
         long long ctx = 0;
         FsListOperation op(new FakeBackend(true, kinds[k]), "t1", "s1", default_limits(l), &ctx, 1LL << 30);
         assert(op.Begin("", "/x", false, false, false).ok());
         tick_to_end(op);
         if(op.EntryCount() == 1) {
            limit = l;
            break;
         }
      }
      assert(limit > 0);
      long long ctx = 0;
      FsListOperation op(new FakeBackend(true, kinds[k]), "t1", "s1", default_limits(limit), &ctx, 1LL << 30);
      assert(op.Begin("", "/x", false, false, false).ok());
      tick_to_end(op);
      assert(op.Info().state == LFTP_API_FS_DONE && op.EntryCount() == 1);
      assert(op.Info().truncated & LFTP_API_FS_TRUNC_MEMORY);
      if(kinds[k] == FakeBackend::LATER_FAILS_TO_START) {
         // The error was counted but did not fit.
         assert(op.Info().items_failed == 1 && op.ItemErrorCount() == 0);
      } else {
         // The new text did not fit: the entry stays as it was listed.
         assert(op.EntryAt(0)->type == LFTP_API_FS_TYPE_UNKNOWN && !strcmp(S(op.EntryAt(0)->user), ""));
         assert(op.Info().items_failed == 0);
      }

      // With room: the error is kept, the attributes are taken, nothing is truncated.
      long long ctx2 = 0;
      FsListOperation roomy(new FakeBackend(true, kinds[k]), "t3", "s1", default_limits(0), &ctx2, 1LL << 30);
      assert(roomy.Begin("", "/x", false, false, false).ok());
      tick_to_end(roomy);
      assert(roomy.Info().state == LFTP_API_FS_DONE && roomy.Info().truncated == 0);
      if(kinds[k] == FakeBackend::LATER_FAILS_TO_START) {
         assert(roomy.ItemErrorCount() == 1);
      } else {
         assert(roomy.EntryAt(0)->type == LFTP_API_FS_TYPE_FILE && !strcmp(S(roomy.EntryAt(0)->user), "someone-with-a-long-name"));
         assert(roomy.EntryAt(0)->has_size && roomy.EntryAt(0)->size == 7);
      }
   }
}

// What the backend adds up for a scan is a lower bound of what the operation
// charges for the same entries, and the difference is exactly the text the
// operation holds that the backend does not count (owner and group).
static void test_scan_bytes_are_a_lower_bound()
{
   const int count = 40;
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, count, "f");   // names of one length, so that every entry weighs the same
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(root).ok());
   policy.Seal();
   const long long overhead = static_cast<long long>(sizeof(ApiFsEntry));
   const long long weight = overhead + 2 * (static_cast<long long>(strlen("f000")) + 1);
   {
      LocalFsBackend be(policy, root);
      xstring resolved;
      assert(be.Resolve(".", true, &resolved).ok());
      ApiStatus err;
      bool was_dir = false;
      // the scan stops at the first entry that takes the sum past the limit
      be.SetScanLimit(0, 39 * weight - 1, overhead);
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(run_poll(be, &err) == FS_READY);
      FileSet *set = be.TakeList(&was_dir);
      assert(set && set->count() == 39);
      delete set;
      be.SetScanLimit(0, 39 * weight, overhead);
      assert(be.StartList(resolved, false, false, 0).ok());
      assert(run_poll(be, &err) == FS_READY);
      set = be.TakeList(&was_dir);
      assert(set && set->count() == count);
      delete set;
   }
   {
      long long ctx = 0;
      FsListOperation op(new LocalFsBackend(policy, root), "t1", "s1", default_limits(0), &ctx, 1LL << 30);
      xstring resolved;
      {
         LocalFsBackend probe(policy, root);
         assert(probe.Resolve(".", true, &resolved).ok());
      }
      assert(op.Begin("", resolved, false, false, false).ok());
      tick_to_end(op);
      assert(op.Info().state == LFTP_API_FS_DONE && op.EntryCount() == count);
      long long text = 0;
      for(int i = 0; i < count; i++) {
         const ApiFsEntry *e = op.EntryAt(i);
         text += static_cast<long long>(strlen(S(e->user))) + 1 + static_cast<long long>(strlen(S(e->group))) + 1;
      }
      assert(ctx >= count * weight);
      assert(ctx == count * weight + text);
   }
   remove_all(base);
}

// A directory of 100 000 entries does not make a tick slow, whatever the order
// in which the file system returns the names. Prints the longest tick.
static void test_large_directory_ticks()
{
   const char *env = getenv("LFTP_API_TEST_BIG_DIR");
   if(!env) {
      (void)fprintf(stderr, "SKIP test_large_directory_ticks: slow, LFTP_API_TEST_BIG_DIR=1 makes it run\n");
      return;
   }
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, 100000, "f");
   {
      FsFixture f(root);
      ApiFsOperation op;
      lftp_api_fs_list_params_t lp = list_params(0);
      lp.limits.max_entries = 1000000;
      lp.limits.max_result_bytes = 64LL * 1024 * 1024;
      assert(f.fs.StartList(f.sid, lp, &op).ok());
      xstring id;
      id.set(S(op.op_id));
      double longest = 0, total = 0;
      int ticks = 0;
      for(;;) {
         assert(f.fs.GetOperation(id, &op).ok());
         if(op.state != LFTP_API_FS_RUNNING)
            break;
         struct timespec t0;
         clock_gettime(CLOCK_MONOTONIC, &t0);
         fs_step(f.fs);
         double d = seconds_since(t0);
         total += d;
         if(d > longest)
            longest = d;
         ticks++;
      }
      (void)fprintf(stderr, "100000 entries: %d ticks, longest %.1f ms, total %.2f s, %ld entries, state %d\n", ticks,
                    longest * 1000, total, op.entry_count, op.state);
      assert(op.state == LFTP_API_FS_DONE);
      assert(longest < 0.5);
   }
   remove_all(base);
}

// ---------------------------------------------------------------------------
// find, du and glob
// ---------------------------------------------------------------------------

static lftp_api_fs_find_params_t find_params(const char *path, bool limit_depth = false, long max_depth = 0)
{
   lftp_api_fs_find_params_t p;
   memset(&p, 0, sizeof(p));
   p.path = path;
   p.limit_depth = limit_depth ? 1 : 0;
   p.max_depth = max_depth;
   return p;
}

static lftp_api_fs_du_params_t du_params(const char *path)
{
   lftp_api_fs_du_params_t p;
   memset(&p, 0, sizeof(p));
   p.path = path;
   return p;
}

static lftp_api_fs_glob_params_t glob_params(const char *pattern, lftp_api_fs_glob_type_t type = LFTP_API_FS_GLOB_ANY)
{
   lftp_api_fs_glob_params_t p;
   memset(&p, 0, sizeof(p));
   p.pattern = pattern;
   p.type = type;
   return p;
}

static ApiFsOperation started_op(FsFixture &f, const ApiStatus &st, const ApiFsOperation &started,
                                 lftp_api_fs_op_kind_t kind, xstring &op_id)
{
   if(!st.ok())
      (void)fprintf(stderr, "Start failed: %d %s\n", static_cast<int>(st.code), S(st.message));
   assert(st.ok());
   assert(started.state == LFTP_API_FS_RUNNING && started.kind == kind);
   op_id.set(S(started.op_id));
   return wait_op(f.fs, op_id);
}

static ApiFsOperation run_find(FsFixture &f, const lftp_api_fs_find_params_t &p, xstring &op_id)
{
   ApiFsOperation started;
   ApiStatus st = f.fs.StartFind(f.sid, p, &started);
   return started_op(f, st, started, LFTP_API_FS_FIND, op_id);
}

static ApiFsOperation run_du(FsFixture &f, const lftp_api_fs_du_params_t &p, xstring &op_id)
{
   ApiFsOperation started;
   ApiStatus st = f.fs.StartDu(f.sid, p, &started);
   return started_op(f, st, started, LFTP_API_FS_DU, op_id);
}

static ApiFsOperation run_glob(FsFixture &f, const lftp_api_fs_glob_params_t &p, xstring &op_id)
{
   ApiFsOperation started;
   ApiStatus st = f.fs.StartGlob(f.sid, p, &started);
   return started_op(f, st, started, LFTP_API_FS_GLOB, op_id);
}

static void write_sized(const xstring &path, int bytes)
{
   xstring text("");
   for(int i = 0; i < bytes; i++)
      text.append('x');
   write_text(path, text);
}

// base/r/{a/{f1(100),b/{f2(2000)}},c(10),.hid,link->a}; root is base/r's parent
static void make_scan_tree(const xstring &base, xstring &root)
{
   xstring r, a, b, p;
   join_path(root, base, "root");
   make_dir(root);
   join_path(r, root, "r");
   make_dir(r);
   join_path(a, r, "a");
   make_dir(a);
   join_path(b, a, "b");
   make_dir(b);
   join_path(p, a, "f1");
   write_sized(p, 100);
   join_path(p, b, "f2");
   write_sized(p, 2000);
   join_path(p, r, "c");
   write_sized(p, 10);
   join_path(p, r, ".hid");
   write_sized(p, 0);
   join_path(p, r, "link");
   make_link("a", p);
}

// The paths of the entries, in order, joined with a space.
static void path_list(xarray_p<ApiFsEntry> &list, xstring &out)
{
   out.set("");
   for(int i = 0; i < list.count(); i++) {
      if(i)
         out.append(' ');
      out.append(S(list[i]->path));
   }
}

static void test_find()
{
   xstring base, root;
   make_base(base);
   make_scan_tree(base, root);
   {
      FsFixture f(root);
      xstring id, paths;
      ApiFsOperation done = run_find(f, find_params("r"), id);
      assert(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
      assert(done.entry_count == 8 && done.truncated == 0 && done.items_failed == 0);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      path_list(list, paths);
      assert(!strcmp(paths, "r r/.hid r/a r/a/b r/a/b/f2 r/a/f1 r/c r/link"));
      assert(list[0]->depth == 0 && list[1]->depth == 1 && list[4]->depth == 3);
      assert(list[0]->type == LFTP_API_FS_TYPE_DIRECTORY && !strcmp(S(list[0]->name), "r"));
      assert(find_entry(list, "link")->type == LFTP_API_FS_TYPE_SYMLINK);
      assert(find_entry(list, "f2")->has_size && find_entry(list, "f2")->size == 2000);
      // a path with trailing slashes is named as typed, without them
      done = run_find(f, find_params("r//"), id);
      assert(done.state == LFTP_API_FS_DONE && !strcmp(S(fetch_entries(f, id)[1]->path), "r/.hid"));

      // an explicit depth is not truncation
      done = run_find(f, find_params("r", true, 1), id);
      assert(done.state == LFTP_API_FS_DONE && done.truncated == 0);
      path_list(fetch_entries(f, id), paths);
      assert(!strcmp(paths, "r r/.hid r/a r/c r/link"));
      done = run_find(f, find_params("r", true, 0), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 1 && done.truncated == 0);
      // the cap is
      lftp_api_fs_find_params_t p = find_params("r");
      p.limits.depth_cap = 1;
      done = run_find(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.truncated == LFTP_API_FS_TRUNC_DEPTH && done.entry_count == 5);
      // a depth that fits below the cap does not set the flag
      p.limit_depth = 1;
      p.max_depth = 1;
      done = run_find(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.truncated == 0 && done.entry_count == 5);

      // every entry that is scanned counts: 8 fit exactly, 7 do not
      p = find_params("r");
      p.limits.max_entries = 8;
      done = run_find(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 8 && done.truncated == 0);
      p.limits.max_entries = 7;
      done = run_find(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 7 && done.truncated == LFTP_API_FS_TRUNC_ENTRIES);
      p.limits.max_entries = 3;
      done = run_find(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 3 && done.truncated == LFTP_API_FS_TRUNC_ENTRIES);
      // which entries of a cut listing are kept is up to the directory order
      assert(!strcmp(S(fetch_entries(f, id)[0]->path), "r"));

      // a missing start fails the operation; a file is its own tree
      done = run_find(f, find_params("nope"), id);
      assert(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
      done = run_find(f, find_params("r/c"), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      assert(fetch_entries(f, id)[0]->type == LFTP_API_FS_TYPE_FILE);
      // bad arguments are refused before an operation exists
      ApiFsOperation none;
      p = find_params("r", true, -1);
      assert(f.fs.StartFind(f.sid, p, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      p = find_params("../r");
      assert(f.fs.StartFind(f.sid, p, &none).code == LFTP_API_ERR_POLICY_DENIED);
      p = find_params("r");
      p.limits.depth_cap = 257;
      assert(f.fs.StartFind(f.sid, p, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   remove_all(base);
}

// Links are entries, never trees: nothing outside the root is read.
static void test_find_does_not_follow_links()
{
   xstring base, root, p, q, outside;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "real");
   make_dir(p);
   join_path(q, p, "x");
   write_sized(q, 5);
   join_path(outside, base, "outside");
   make_dir(outside);
   join_path(q, outside, "sentinel");
   write_sized(q, 7777);
   join_path(p, root, "out");
   make_link(outside, p);
   join_path(p, root, "rel");
   make_link("real", p);
   {
      FsFixture f(root);
      xstring id, paths;
      ApiFsOperation done = run_find(f, find_params(0), id);
      assert(done.state == LFTP_API_FS_DONE && done.items_failed == 0);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      path_list(list, paths);
      assert(!strcmp(paths, ". out real real/x rel"));
      assert(find_entry(list, "out")->type == LFTP_API_FS_TYPE_SYMLINK);
      assert(strstr(paths, "sentinel") == 0);
      done = run_du(f, du_params(0), id);
      assert(done.state == LFTP_API_FS_DONE && done.byte_count < 7777);
      done = run_glob(f, glob_params("*/*"), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      assert(!strcmp(S(fetch_entries(f, id)[0]->path), "real/x"));
      // a typed base is resolved like any operand: through a link to outside it is refused
      ApiFsOperation none;
      assert(f.fs.StartGlob(f.sid, glob_params("out/*"), &none).code == LFTP_API_ERR_POLICY_DENIED);
   }
   remove_all(base);
}

// The listing of r/z fails after r was listed: the failure is one item, the rest is there.
static void test_find_unreadable_subdirectory()
{
   xstring base, root, r, a, z, p, outside;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(r, root, "r");
   make_dir(r);
   join_path(a, r, "a");
   make_dir(a);
   add_files(a, 600, "f");
   join_path(z, r, "z");
   make_dir(z);
   join_path(p, z, "inner");
   make_file(p);
   join_path(outside, base, "outside");
   make_dir(outside);
   join_path(p, outside, "sentinel");
   make_file(p);
   {
      FsFixture f(root);
      ApiFsOperation op;
      assert(f.fs.StartFind(f.sid, find_params("r"), &op).ok());
      xstring id, z_moved;
      id.set(S(op.op_id));
      // step until an entry below r/a is reported: r is listed completely by then
      bool below = false;
      for(int i = 0; i < 10000 && !below; i++) {
         fs_step(f.fs);
         assert(f.fs.GetOperation(id, &op).ok());
         assert(op.state == LFTP_API_FS_RUNNING);
         xarray_p<ApiFsEntry> &list = fetch_entries(f, id, 0, 10000);
         for(int k = 0; k < list.count(); k++) {
            if(!strncmp(S(list[k]->path), "r/a/", 4))
               below = true;
         }
      }
      assert(below);
      join_path(z_moved, r, "z.moved");
      rename_to(z, z_moved);
      make_link(outside, z);
      op = wait_op(f.fs, id);
      assert(op.state == LFTP_API_FS_DONE && op.error_code == LFTP_API_OK);
      assert(op.items_failed == 1);
      // r, a, 600 files, z; z.moved was not in the listing of r
      assert(op.entry_count == 603);
      xarray_p<ApiFsItemError> &errors = error_scratch();
      assert(f.fs.GetItemErrors(id, errors).ok());
      assert(errors.count() == 1 && !strcmp(S(errors[0]->path), "r/z"));
      assert(errors[0]->code == LFTP_API_ERR_POLICY_DENIED);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id, 0, 10000);
      for(int k = 0; k < list.count(); k++)
         assert(!strstr(S(list[k]->path), "sentinel"));
   }
   remove_all(base);
}

// An entry whose attributes cannot be read is reported, never entered, and its reason is an item error.
static void check_find_unreadable_entry(const char *root)
{
   FsFixture f(root);
   xstring id;
   ApiFsOperation done = run_find(f, find_params("ro"), id);
   assert(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   assert(done.entry_count == 3 && done.items_failed == 2);
   xstring paths;
   xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
   path_list(list, paths);
   assert(!strcmp(paths, "ro ro/a ro/b"));
   assert(list[1]->type == LFTP_API_FS_TYPE_UNKNOWN && list[2]->type == LFTP_API_FS_TYPE_UNKNOWN);
   xarray_p<ApiFsItemError> &errors = error_scratch();
   assert(f.fs.GetItemErrors(id, errors).ok());
   assert(errors.count() == 2 && !strcmp(S(errors[0]->path), "ro/a") && !strcmp(S(errors[1]->path), "ro/b"));
   assert(errors[0]->code == LFTP_API_ERR_POLICY_DENIED && errors[0]->sys_errno == EACCES);
}

static void test_find_unreadable_entries()
{
   xstring base, root, ro, p;
   make_base(base);
   join_path(root, base, "root");
   join_path(ro, root, "ro");
   make_dir(root);
   make_dir(ro);
   join_path(p, ro, "a");
   make_file(p);
   join_path(p, ro, "b");
   make_file(p);
   assert(chmod(base, 0755) == 0);
   assert(chmod(root, 0755) == 0);
   assert(chmod(ro, 0444) == 0);
   if(getuid() == 0) {
      pid_t pid = fork();
      assert(pid >= 0);
      if(pid == 0) {
         if(setgid(65534) != 0 || setuid(65534) != 0)
            _exit(1);
         check_find_unreadable_entry(root);
         _exit(0);
      }
      int status = 0;
      assert(waitpid(pid, &status, 0) == pid);
      assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
   } else {
      check_find_unreadable_entry(root);
   }
   assert(chmod(ro, 0700) == 0);
   remove_all(base);
}

static void test_find_at_the_root()
{
   xstring base, root;
   make_base(base);
   make_scan_tree(base, root);
   {
      // the session's directory is the allowed root itself
      FsFixture f(root);
      xstring id, paths;
      ApiFsOperation done = run_find(f, find_params(0), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 9);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      assert(!strcmp(S(list[0]->path), ".") && list[0]->type == LFTP_API_FS_TYPE_DIRECTORY);
      assert(find_entry(list, "f2") != 0 && !strcmp(S(find_entry(list, "f2")->path), "r/a/b/f2"));
      done = run_find(f, find_params(""), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 9);
      done = run_du(f, du_params(0), id);
      assert(done.state == LFTP_API_FS_DONE && done.byte_count == 2111);
      done = run_du(f, du_params(""), id);
      assert(done.state == LFTP_API_FS_DONE && done.byte_count == 2111);
      xstring op_id;
      done = run_list(f, list_params(0, true), op_id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      done = run_glob(f, glob_params("r/*"), id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 3);
   }
   remove_all(base);
}

static void du_entries(xarray_p<ApiFsEntry> &list, xstring &out)
{
   out.set("");
   for(int i = 0; i < list.count(); i++)
      out.appendf("%s%s=%lld/%lld", i ? " " : "", S(list[i]->path), list[i]->size, list[i]->du_files);
}

static void test_du()
{
   xstring base, root;
   make_base(base);
   make_scan_tree(base, root);
   {
      FsFixture f(root);
      xstring id, text;
      // exact bytes; the link counts as its own size (1), a directory as nothing
      ApiFsOperation done = run_du(f, du_params("r"), id);
      assert(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
      assert(done.byte_count == 2111 && done.entry_count == 3 && done.truncated == 0);
      du_entries(fetch_entries(f, id), text);
      assert(!strcmp(text, "r/a/b=2000/1 r/a=2100/2 r=2111/5"));
      assert(fetch_entries(f, id)[2]->depth == 0 && fetch_entries(f, id)[0]->depth == 2);

      lftp_api_fs_du_params_t p = du_params("r");
      p.block_size = 1024;
      done = run_du(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.byte_count == 2048 + 1024 + 1024 + 0 + 1024);
      du_entries(fetch_entries(f, id), text);
      assert(!strcmp(text, "r/a/b=2048/1 r/a=3072/2 r=5120/5"));

      p = du_params("r");
      p.separate_dirs = 1;
      done = run_du(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.byte_count == 2111);
      du_entries(fetch_entries(f, id), text);
      assert(!strcmp(text, "r/a/b=2000/1 r/a=100/1 r=11/3"));

      p = du_params("r");
      p.all_files = 1;
      done = run_du(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 8);
      du_entries(fetch_entries(f, id), text);
      assert(!strcmp(text, "r/.hid=0/1 r/a/b/f2=2000/1 r/a/b=2000/1 r/a/f1=100/1 r/a=2100/2 r/c=10/1 r/link=1/1 r=2111/5"));
      assert(find_entry(fetch_entries(f, id), "f2")->type == LFTP_API_FS_TYPE_FILE);

      static const char *const excluded[] = { "f*" };
      p = du_params("r");
      p.exclude_globs = excluded;
      p.exclude_count = 1;
      done = run_du(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.byte_count == 11);
      du_entries(fetch_entries(f, id), text);
      assert(!strcmp(text, "r/a/b=0/0 r/a=0/0 r=11/3"));

      // max_depth is the deepest directory reported; all levels are counted
      p = du_params("r");
      p.limit_depth = 1;
      p.max_depth = 0;
      done = run_du(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 1 && done.byte_count == 2111 && done.truncated == 0);
      du_entries(fetch_entries(f, id), text);
      assert(!strcmp(text, "r=2111/5"));
      p.max_depth = 1;
      done = run_du(f, p, id);
      du_entries(fetch_entries(f, id), text);
      assert(!strcmp(text, "r/a=2100/2 r=2111/5"));
      // a file
      done = run_du(f, du_params("r/c"), id);
      assert(done.state == LFTP_API_FS_DONE && done.byte_count == 10);
      du_entries(fetch_entries(f, id), text);
      assert(!strcmp(text, "r/c=10/1"));

      // the depth cap cuts the tree and says so
      p = du_params("r");
      p.limits.depth_cap = 1;
      done = run_du(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && done.truncated == LFTP_API_FS_TRUNC_DEPTH);
      // scanned entries count, reported or not
      p = du_params("r");
      p.limits.max_entries = 5;
      done = run_du(f, p, id);
      assert(done.state == LFTP_API_FS_DONE && (done.truncated & LFTP_API_FS_TRUNC_ENTRIES));

      ApiFsOperation none;
      p = du_params("r");
      p.block_size = -1;
      assert(f.fs.StartDu(f.sid, p, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      p = du_params("r");
      p.exclude_count = 1;   // no array
      assert(f.fs.StartDu(f.sid, p, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   remove_all(base);
}

static void glob_paths(FsFixture &f, const lftp_api_fs_glob_params_t &p, xstring &paths, ApiFsOperation *out = 0)
{
   xstring id;
   ApiFsOperation done = run_glob(f, p, id);
   assert(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   path_list(fetch_entries(f, id), paths);
   if(out)
      *out = done;
}

static void test_glob()
{
   xstring base, root, r, p, q;
   make_base(base);
   make_scan_tree(base, root);
   join_path(r, root, "r");
   // lit/{*, x}: a name that is a wildcard
   join_path(p, r, "lit");
   make_dir(p);
   join_path(q, p, "*");
   make_file(q);
   join_path(q, p, "x");
   make_file(q);
   {
      FsFixture f(r.get());   // the session's directory is r, the allowed root too
      xstring paths;
      ApiFsOperation done;
      glob_paths(f, glob_params("*"), paths, &done);
      assert(!strcmp(paths, "a c link lit") && done.truncated == 0);
      glob_paths(f, glob_params("a/*"), paths);
      assert(!strcmp(paths, "a/b a/f1"));
      glob_paths(f, glob_params("*/f?"), paths);
      assert(!strcmp(paths, "a/f1"));
      glob_paths(f, glob_params("[ac]"), paths);
      assert(!strcmp(paths, "a c"));
      glob_paths(f, glob_params(".h*"), paths);
      assert(!strcmp(paths, ".hid"));
      glob_paths(f, glob_params("lit/*"), paths);
      assert(!strcmp(paths, "lit/* lit/x"));
      glob_paths(f, glob_params("lit/\\*"), paths);
      assert(!strcmp(paths, "lit/*"));
      glob_paths(f, glob_params("zz*"), paths, &done);
      assert(!strcmp(paths, "") && done.entry_count == 0);
      glob_paths(f, glob_params("a//b/*"), paths);
      assert(!strcmp(paths, "a/b/f2"));
      glob_paths(f, glob_params("a/b"), paths);   // no wildcard: the path itself
      assert(!strcmp(paths, "a/b"));
      glob_paths(f, glob_params("a/nope"), paths);
      assert(!strcmp(paths, ""));

      // type filters: links are kept by both, as Glob::add does
      glob_paths(f, glob_params("*", LFTP_API_FS_GLOB_DIRS), paths);
      assert(!strcmp(paths, "a link lit"));
      glob_paths(f, glob_params("*", LFTP_API_FS_GLOB_FILES), paths);
      assert(!strcmp(paths, "c link"));
      glob_paths(f, glob_params("a/*", LFTP_API_FS_GLOB_FILES), paths);
      assert(!strcmp(paths, "a/f1"));

      // a link is a result, never a directory to look into
      glob_paths(f, glob_params("l*/*"), paths);
      assert(!strcmp(paths, "lit/* lit/x"));
      // "link" has no wildcard, so it is the base, resolved like an operand
      glob_paths(f, glob_params("link/*"), paths);
      assert(!strcmp(paths, "link/b link/f1"));

      // the paths are operands: a result can be listed again
      xstring id;
      glob_paths(f, glob_params("lit/\\*"), paths);
      ApiFsOperation lst = run_list(f, list_params("lit/*", true), id);
      assert(lst.state == LFTP_API_FS_DONE && lst.entry_count == 1);

      // every scanned entry counts, matched or not (r holds .hid, a, c, link, lit)
      lftp_api_fs_glob_params_t gp = glob_params("zz*");
      gp.limits.max_entries = 4;
      done = run_glob(f, gp, id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 0 && done.truncated == LFTP_API_FS_TRUNC_ENTRIES);
      gp.limits.max_entries = 5;
      done = run_glob(f, gp, id);
      assert(done.state == LFTP_API_FS_DONE && done.truncated == 0);

      ApiFsOperation none;
      assert(f.fs.StartGlob(f.sid, glob_params("../*"), &none).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartGlob(f.sid, glob_params("a/../*"), &none).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartGlob(f.sid, glob_params(""), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartGlob(f.sid, glob_params(0), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartGlob(f.sid, glob_params("bm:x/*"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartGlob(f.sid, glob_params("/etc/*"), &none).code == LFTP_API_ERR_POLICY_DENIED);
   }
   remove_all(base);
}

// The result memory limit cuts a walk and says so, also for entries that are scanned but not kept.
static void test_walk_memory_limit()
{
   xstring base, root, d;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(d, root, "d");
   make_dir(d);
   add_files(d, 600, "f");
   {
      FsFixture f(root);
      xstring id;
      lftp_api_fs_find_params_t fp = find_params("d");
      fp.limits.max_result_bytes = 20000;
      ApiFsOperation done = run_find(f, fp, id);
      assert(done.state == LFTP_API_FS_DONE && done.truncated == LFTP_API_FS_TRUNC_MEMORY);
      assert(done.entry_count > 10 && done.entry_count < 300);
      lftp_api_fs_glob_params_t gp = glob_params("d/zz*");
      gp.limits.max_result_bytes = 20000;
      done = run_glob(f, gp, id);
      assert(done.state == LFTP_API_FS_DONE && done.entry_count == 0 && done.truncated == LFTP_API_FS_TRUNC_MEMORY);
      lftp_api_fs_du_params_t dp = du_params("d");
      dp.limits.max_result_bytes = 20000;
      done = run_du(f, dp, id);
      assert(done.state == LFTP_API_FS_DONE && (done.truncated & LFTP_API_FS_TRUNC_MEMORY));
      assert(done.byte_count == 0);   // empty files
      // the entry limit, with the same tree
      gp = glob_params("d/zz*");
      gp.limits.max_entries = 599;
      done = run_glob(f, gp, id);
      assert(done.state == LFTP_API_FS_DONE && done.truncated == LFTP_API_FS_TRUNC_ENTRIES);
      gp.limits.max_entries = 600;
      done = run_glob(f, gp, id);
      assert(done.state == LFTP_API_FS_DONE && done.truncated == 0);
   }
   remove_all(base);
}

// A walk that is cancelled or whose context goes away holds no stale state.
static void test_walk_cancel_and_teardown()
{
   xstring base, root;
   make_base(base);
   make_scan_tree(base, root);
   const int before = count_open_descriptors();
   {
      FsFixture f(root);
      ApiFsOperation op;
      assert(f.fs.StartFind(f.sid, find_params("r"), &op).ok());
      xstring id(S(op.op_id));
      assert(f.fs.CancelOperation(id).ok());
      assert(f.fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      assert(f.fs.ReleaseOperation(id).ok());
      // cancelled in the middle of a directory that is held in memory: the results stay
      xstring big;
      join_path(big, root, "r/a");
      add_files(big, 600, "g");
      for(int kind = 0; kind < 2; kind++) {
         if(kind == 0)
            assert(f.fs.StartFind(f.sid, find_params("r"), &op).ok());
         else
            assert(f.fs.StartDu(f.sid, du_params("r"), &op).ok());
         id.set(S(op.op_id));
         for(int i = 0; i < 100; i++) {
            fs_step(f.fs);
            assert(f.fs.GetOperation(id, &op).ok());
            // a du reports directories when they are complete: it is stopped after two steps
            if(op.state != LFTP_API_FS_RUNNING || (kind == 0 ? op.entry_count >= 3 : i >= 1))
               break;
         }
         assert(op.state == LFTP_API_FS_RUNNING);
         assert(f.fs.CancelOperation(id).ok());
         assert(f.fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
         for(int i = 0; i < 5; i++)
            fs_step(f.fs);
         assert(f.fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
         assert(f.fs.ReleaseOperation(id).ok());
      }
      // left running when the fixture goes away, for each kind
      assert(f.fs.StartFind(f.sid, find_params("r"), &op).ok());
      assert(f.fs.StartDu(f.sid, du_params("r"), &op).ok());
      assert(f.fs.StartGlob(f.sid, glob_params("r/*/*"), &op).ok());
   }
   assert(count_open_descriptors() == before);
   remove_all(base);
}

// ---------------------------------------------------------------------------
// What a walk says it saw: WasCut(), Complete() and Leave(whole)
// ---------------------------------------------------------------------------

struct ScriptEntry {
   xstring name;
   int type;   // a FileInfo type, or -1 for none
   ScriptEntry() : type(-1) {}
};

struct ScriptDir {
   xstring path;
   RefArray<ScriptEntry> entries;
   bool list_fails, itself_fails;
   ApiStatus status;
   ScriptDir() : list_fails(false), itself_fails(false) {}
};

// A backend that serves listings from a table; a path that is not in it is NOT_FOUND.
class ScriptBackend : public FsBackend {
   RefArray<ScriptDir> dirs;
   const ScriptDir *current;
   bool want_itself;
   bool local;

   ScriptDir *Find(const char *path) const
   {
      for(int i = 0; i < dirs.count(); i++) {
         if(!strcmp(dirs[i]->path, path))
            return dirs[i].get_non_const();
      }
      return 0;
   }

public:
   xstring started;   // "path\n" for a listing, "@path\n" for one path by itself
   explicit ScriptBackend(bool is_local = false) : current(0), want_itself(false), local(is_local) {}
   ScriptDir *Dir(const char *path)
   {
      ScriptDir *d = Find(path);
      if(!d) {
         d = new ScriptDir;
         d->path.set(path);
         dirs.append(d);
      }
      return d;
   }
   void Add(const char *dir, const char *name, int type)
   {
      ScriptEntry *e = new ScriptEntry;
      e->name.set(name);
      e->type = type;
      Dir(dir)->entries.append(e);
      if(type == FileInfo::DIRECTORY) {
         xstring child;
         child.setf("%s/%s", strcmp(dir, "/") ? dir : "", name);
         Dir(child);
      }
   }
   void Fail(const char *dir, lftp_api_err_t code)
   {
      ScriptDir *d = Dir(dir);
      d->list_fails = true;
      d->status = ApiStatus::Error(code, "scripted failure", "path");
   }
   void FailItself(const char *path, lftp_api_err_t code)
   {
      ScriptDir *d = Dir(path);
      d->itself_fails = true;
      d->status = ApiStatus::Error(code, "scripted failure", "path");
   }
   bool IsLocal() const { return local; }
   ApiStatus Resolve(const char *operand, bool, xstring *resolved)
   {
      resolved->set(operand);
      return ApiStatus::Ok();
   }
   ApiStatus StartList(const char *path, bool itself, bool, unsigned)
   {
      started.appendf("%s%s\n", itself ? "@" : "", path);
      current = Find(path);
      want_itself = itself;
      return ApiStatus::Ok();
   }
   ApiStatus StartRead(const char *, long long) { return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no"); }
   ApiStatus StartMutation(const FsMutation &) { return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no"); }
   fs_poll_t Poll(ApiStatus *err)
   {
      if(!current) {
         *err = ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such path", "path");
         return FS_FAILED;
      }
      if(want_itself ? current->itself_fails : current->list_fails) {
         *err = current->status;
         return FS_FAILED;
      }
      return FS_READY;
   }
   FileSet *TakeList(bool *was_directory)
   {
      FileSet *set = new FileSet;
      if(was_directory)
         *was_directory = true;
      if(want_itself) {
         const char *slash = strrchr(current->path, '/');
         FileInfo *fi = new FileInfo(slash && slash[1] ? slash + 1 : current->path.get());
         fi->SetType(FileInfo::DIRECTORY);
         set->Add(fi);
         return set;
      }
      for(int i = 0; i < current->entries.count(); i++) {
         const ScriptEntry *e = current->entries[i];
         FileInfo *fi = new FileInfo(e->name);
         if(e->type >= 0)
            fi->SetType(static_cast<FileInfo::type>(e->type));
         set->Add(fi);
      }
      return set;
   }
   int Read(char *, int, bool *) { return -1; }
   void Abort() {}
   void GetLocation(xstring_c *cwd, xstring_c *home) const
   {
      if(cwd)
         cwd->set("/");
      if(home)
         home->set("");
   }
};

// Writes down what a walk reports.
class RecordingSink : public FsScanSink {
public:
   xstring events;          // one line per event, starting with a newline
   xstring stop_at;         // the typed path at which Visit() says stop
   long long budget;
   long long held, peak_held, hold_cap;
   int failures;
   RecordingSink() : budget(1LL << 40), held(0), peak_held(0), hold_cap(1LL << 40), failures(0) { events.set("\n"); }
   bool Visit(const FileInfo &, const FsScanNode &node)
   {
      events.appendf("V %s%s\n", S(node.path), node.operable ? "" : " !operable");
      if(node.operable)
         assert(node.resolved.get() && node.resolved.get()[0]);
      else
         assert(!node.resolved.get() || !node.resolved.get()[0]);
      return !(stop_at.length() > 0 && !strcmp(stop_at, S(node.path)));
   }
   void Leave(const FsScanNode &dir, bool whole)
   {
      events.appendf("L %s %d %s\n", S(dir.path), whole ? 1 : 0, S(dir.resolved));
   }
   void Failed(const FsScanNode &node, const ApiStatus &)
   {
      failures++;
      events.appendf("F %s\n", S(node.path));
   }
   long long BudgetBytes() { return budget; }
   bool Hold(long long bytes)
   {
      if(held + bytes > hold_cap)
         return false;
      held += bytes;
      if(held > peak_held)
         peak_held = held;
      return true;
   }
   void Unhold(long long bytes)
   {
      held -= bytes;
      assert(held >= 0);
   }
   // 1 or 0 as Leave() said it, -1 when the directory was not left
   int Whole(const char *path) const
   {
      xstring key;
      key.setf("\nL %s 1 ", path);
      if(strstr(events, key))
         return 1;
      key.setf("\nL %s 0 ", path);
      return strstr(events, key) ? 0 : -1;
   }
   bool Saw(const char *line) const
   {
      xstring key;
      key.setf("\n%s\n", line);
      return strstr(events, key) != 0;
   }
};

struct ScanOutcome {
   fs_poll_t result;
   bool complete, cut, entries, memory, depth;
};

static ScanOutcome run_scan(FsBackend &be, RecordingSink &sink, long max_depth = -1, long depth_cap = 64,
                            long max_entries = 100000, long long overhead = 0)
{
   FsTreeScan scan(be, sink, max_depth, false);
   scan.SetLimits(depth_cap, max_entries, overhead);
   assert(scan.StartTree("/t", "t").ok());
   ScanOutcome out;
   ApiStatus err;
   out.result = FS_PENDING;
   for(int i = 0; i < 10000 && out.result == FS_PENDING; i++)
      out.result = scan.Poll(&err);
   out.complete = scan.Complete();
   out.cut = scan.WasCut();
   out.entries = scan.EntriesCut();
   out.memory = scan.MemoryCut();
   out.depth = scan.DepthWasCut();
   assert(sink.held == 0);   // what the walk held is back, however it ended
   return out;
}

// /t/{a/f1, m, z/g}: a is read before m, z after it; the caller fills m.
static void scripted_tree(ScriptBackend &be)
{
   be.Add("/t", "a", FileInfo::DIRECTORY);
   be.Add("/t", "m", FileInfo::DIRECTORY);
   be.Add("/t", "z", FileInfo::DIRECTORY);
   be.Add("/t/a", "f1", FileInfo::NORMAL);
   be.Add("/t/z", "g", FileInfo::NORMAL);
}

static void test_scan_states_what_it_saw()
{
   // A plain tree, with an empty directory and a link: everything is whole.
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Add("/t/m", "x1", FileInfo::NORMAL);
      be.Add("/t/m", "n", FileInfo::DIRECTORY);
      be.Add("/t/m", "ln", FileInfo::SYMLINK);
      RecordingSink sink;
      ScanOutcome o = run_scan(be, sink);
      assert(o.result == FS_READY && o.complete && !o.cut && !o.entries && !o.memory && !o.depth);
      assert(sink.failures == 0);
      assert(sink.Whole("t/a") == 1 && sink.Whole("t/m") == 1 && sink.Whole("t/m/n") == 1);
      assert(sink.Whole("t/z") == 1 && sink.Whole("t") == 1);
      assert(sink.peak_held > 0);
      // the node carries the path as the walk resolved it
      assert(sink.Saw("L t/a 1 /t/a") && sink.Saw("L t 1 /t") && sink.Saw("L t/m/n 1 /t/m/n"));
   }
   // An entry cut: the directory read before is whole, the cut one and what follows are not.
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Add("/t/m", "x1", FileInfo::NORMAL);
      be.Add("/t/m", "x2", FileInfo::NORMAL);
      be.Add("/t/m", "x3", FileInfo::NORMAL);
      RecordingSink sink;
      // the start, t's three entries and a's one make 5; m may show 2 of its 3
      ScanOutcome o = run_scan(be, sink, -1, 64, 7);
      assert(o.result == FS_READY && !o.complete && o.cut && o.entries && !o.memory && !o.depth);
      assert(sink.Whole("t/a") == 1);
      assert(sink.Whole("t/m") == 0 && sink.Whole("t/z") == 0 && sink.Whole("t") == 0);
      assert(sink.Saw("V t/m/x2") && !sink.Saw("V t/m/x3"));
      // exactly as many entries as the limit: not a cut
      RecordingSink sink2;
      ScriptBackend be2;
      scripted_tree(be2);
      be2.Add("/t/m", "x1", FileInfo::NORMAL);
      be2.Add("/t/m", "x2", FileInfo::NORMAL);
      be2.Add("/t/m", "x3", FileInfo::NORMAL);
      o = run_scan(be2, sink2, -1, 64, 9);
      assert(o.result == FS_READY && o.complete && !o.cut);
      assert(sink2.Whole("t") == 1);
   }
   // A memory cut.
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Add("/t/m", "x1", FileInfo::NORMAL);
      be.Add("/t/m", "x2", FileInfo::NORMAL);
      be.Add("/t/m", "x3", FileInfo::NORMAL);
      RecordingSink sink;
      sink.budget = 12;   // an entry weighs twice its name and the terminator: 4 for "a", 6 for "x1"
      ScanOutcome o = run_scan(be, sink);
      assert(o.result == FS_READY && !o.complete && o.cut && o.memory && !o.entries && !o.depth);
      assert(sink.Whole("t/a") == 1);
      assert(sink.Whole("t/m") == 0 && sink.Whole("t/z") == 0 && sink.Whole("t") == 0);
   }
   // The memory that a held listing takes counts against the context, and an
   // unaffordable listing is a memory cut.
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Add("/t/m", "x1", FileInfo::NORMAL);
      RecordingSink sink;
      sink.hold_cap = 1;   // not even the first listing
      ScanOutcome o = run_scan(be, sink);
      assert(o.result == FS_READY && !o.complete && o.cut && o.memory);
      assert(sink.Whole("t") == 0 && !sink.Saw("V t/a"));
   }
   // The depth cap: a cut. The directory beyond it is not whole; the sibling after it still is read.
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Add("/t/m", "n", FileInfo::DIRECTORY);
      be.Add("/t/m/n", "y", FileInfo::NORMAL);
      RecordingSink sink;
      ScanOutcome o = run_scan(be, sink, -1, 2);
      assert(o.result == FS_READY && !o.complete && o.cut && o.depth && !o.entries && !o.memory);
      assert(sink.Whole("t/a") == 1 && sink.Whole("t/m/n") == 0 && sink.Whole("t/m") == 0);
      assert(sink.Whole("t/z") == 1 && sink.Whole("t") == 0);
   }
   // max_depth is no cut, and the walk is not complete.
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Add("/t/m", "n", FileInfo::DIRECTORY);
      be.Add("/t/m/n", "y", FileInfo::NORMAL);
      RecordingSink sink;
      ScanOutcome o = run_scan(be, sink, 2);
      assert(o.result == FS_READY && !o.complete && !o.cut && !o.depth);
      assert(sink.Whole("t/a") == 1 && sink.Whole("t/m/n") == 0 && sink.Whole("t/m") == 0);
      assert(sink.Whole("t/z") == 1 && sink.Whole("t") == 0);
   }
   // A subdirectory that cannot be read: reported, not a cut.
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Add("/t/m", "n", FileInfo::DIRECTORY);
      be.Fail("/t/m/n", LFTP_API_ERR_POLICY_DENIED);
      RecordingSink sink;
      ScanOutcome o = run_scan(be, sink);
      assert(o.result == FS_READY && !o.complete && !o.cut);
      assert(sink.failures == 1 && sink.Saw("F t/m/n"));
      assert(sink.Whole("t/m/n") == 0 && sink.Whole("t/m") == 0 && sink.Whole("t") == 0);
      assert(sink.Whole("t/a") == 1 && sink.Whole("t/z") == 1);
   }
   // A name that is data: visited, never operable, not a cut.
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Add("/t/m", "p\nq", FileInfo::NORMAL);
      RecordingSink sink;
      ScanOutcome o = run_scan(be, sink);
      assert(o.result == FS_READY && !o.complete && !o.cut);
      assert(sink.Saw("V  !operable"));
      assert(sink.Whole("t/m") == 0 && sink.Whole("t") == 0 && sink.Whole("t/a") == 1 && sink.Whole("t/z") == 1);
   }
   // An entry of unknown type, on a remote and on a local backend (inspected, and it can or cannot be read).
   for(int kind = 0; kind < 3; kind++) {
      ScriptBackend be(kind > 0);
      scripted_tree(be);
      be.Add("/t/m", "u", -1);
      if(kind == 1)
         be.FailItself("/t/m/u", LFTP_API_ERR_POLICY_DENIED);
      if(kind == 2)
         be.Dir("/t/m/u");
      RecordingSink sink;
      ScanOutcome o = run_scan(be, sink);
      assert(o.result == FS_READY && !o.complete && !o.cut);
      assert(sink.failures == (kind == 1 ? 1 : 0));
      assert(sink.Whole("t/m") == 0 && sink.Whole("t") == 0 && sink.Whole("t/a") == 1 && sink.Whole("t/z") == 1);
   }
   // The sink stops the walk: a cut, no Leave() after it.
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Add("/t/m", "x1", FileInfo::NORMAL);
      RecordingSink sink;
      sink.stop_at.set("t/m");
      ScanOutcome o = run_scan(be, sink);
      assert(o.result == FS_READY && !o.complete && o.cut && !o.entries && !o.memory && !o.depth);
      assert(sink.Whole("t/a") == 1 && sink.Whole("t/m") == -1 && sink.Whole("t") == -1);
   }
   // The listing of the start path fails: FAILED, never complete.
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Fail("/t", LFTP_API_ERR_POLICY_DENIED);
      RecordingSink sink;
      ScanOutcome o = run_scan(be, sink);
      assert(o.result == FS_FAILED && !o.complete);
   }
   // A walk that is abandoned is not complete, also when Poll() is called afterwards.
   {
      ScriptBackend be;
      scripted_tree(be);
      RecordingSink sink;
      FsTreeScan scan(be, sink, -1, false);
      assert(scan.StartTree("/t", "t").ok());
      assert(!scan.Complete());
      scan.Abandon();
      ApiStatus err;
      assert(scan.Poll(&err) == FS_READY && !scan.Complete());
   }
}

// glob: a base that is not there matches nothing; other errors at the start stay errors;
// an entry that cannot be inspected in a component that leads on is reported.
static void test_pattern_walk_starts_and_inspects()
{
   static const char *const patterns[] = { "", "*", "*/x*" };
   for(size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
      ScriptBackend be;
      RecordingSink sink;
      FsTreeScan scan(be, sink, -1, false);
      assert(scan.StartPattern("/nope", "nope", patterns[i], LFTP_API_FS_GLOB_ANY).ok());
      ApiStatus err;
      fs_poll_t r = FS_PENDING;
      for(int k = 0; k < 100 && r == FS_PENDING; k++)
         r = scan.Poll(&err);
      assert(r == FS_READY && err.ok() && scan.Complete() && sink.Saw("V nope") == false);
   }
   {
      ScriptBackend be;
      scripted_tree(be);
      be.Fail("/t", LFTP_API_ERR_POLICY_DENIED);
      RecordingSink sink;
      FsTreeScan scan(be, sink, -1, false);
      assert(scan.StartPattern("/t", "t", "*", LFTP_API_FS_GLOB_ANY).ok());
      ApiStatus err;
      fs_poll_t r = FS_PENDING;
      for(int k = 0; k < 100 && r == FS_PENDING; k++)
         r = scan.Poll(&err);
      assert(r == FS_FAILED && err.code == LFTP_API_ERR_POLICY_DENIED && !scan.Complete());
   }
   // "*/x*": the entry "m" has neither type nor mode and cannot be inspected
   for(int kind = 0; kind < 3; kind++) {
      ScriptBackend be(kind < 2);
      be.Add("/t", "a", FileInfo::DIRECTORY);
      be.Add("/t/a", "x1", FileInfo::NORMAL);
      be.Add("/t", "m", -1);
      if(kind == 0)
         be.FailItself("/t/m", LFTP_API_ERR_POLICY_DENIED);
      if(kind == 1)
         be.Dir("/t/m");
      RecordingSink sink;
      FsTreeScan scan(be, sink, -1, false);
      assert(scan.StartPattern("/t", "t", "*/x*", LFTP_API_FS_GLOB_ANY).ok());
      ApiStatus err;
      fs_poll_t r = FS_PENDING;
      for(int k = 0; k < 100 && r == FS_PENDING; k++)
         r = scan.Poll(&err);
      assert(r == FS_READY && sink.Saw("V t/a/x1"));
      assert(sink.failures == (kind == 0 ? 1 : 0));
      assert(!scan.Complete());   // "m" may have led on
   }
}

static void test_glob_quoting()
{
   xstring base, rest;
   bool dirs = false;
   // a backslash makes the next character literal, whatever it is
   fs_glob_split("d\\a/x*", base, rest, &dirs);
   assert(!strcmp(base, "da") && !strcmp(rest, "x*"));
   fs_glob_split("a\\*b/c\\\\d", base, rest, &dirs);
   assert(!strcmp(base, "a*b/c\\d") && !strcmp(rest, ""));
   fs_glob_split("\\a*", base, rest, &dirs);
   assert(!strcmp(base, "") && !strcmp(rest, "\\a*"));
   fs_glob_split("ab\\", base, rest, &dirs);   // nothing follows it: itself
   assert(!strcmp(base, "ab\\") && !strcmp(rest, ""));
   // and the same text matches the same names
   assert(fnmatch("\\a*", "abc", FNM_PERIOD) == 0 && fnmatch("\\a*", "\\abc", FNM_PERIOD) != 0);

   xstring tree, root, p;
   make_base(tree);
   join_path(root, tree, "root");
   make_dir(root);
   join_path(p, root, "a");
   make_file(p);
   join_path(p, root, "abc");
   make_file(p);
   join_path(p, root, "x*y");
   make_file(p);
   {
      FsFixture f(root);
      xstring id, paths;
      ApiFsOperation done = run_glob(f, glob_params("\\a"), id);
      assert(done.state == LFTP_API_FS_DONE);
      path_list(fetch_entries(f, id), paths);
      assert(!strcmp(paths, "a"));
      done = run_glob(f, glob_params("\\a*"), id);
      assert(done.state == LFTP_API_FS_DONE);
      path_list(fetch_entries(f, id), paths);
      assert(!strcmp(paths, "a abc"));
      done = run_glob(f, glob_params("x\\*y"), id);
      assert(done.state == LFTP_API_FS_DONE);
      path_list(fetch_entries(f, id), paths);
      assert(!strcmp(paths, "x*y"));
   }
   remove_all(tree);
}

// A missing base of a glob matches nothing, with and without a wildcard after it.
static void test_glob_missing_base()
{
   xstring tree, root;
   make_base(tree);
   make_scan_tree(tree, root);
   {
      FsFixture f(root);
      static const char *const patterns[] = { "nope", "nope/*", "nope/*/x", "r/nope/*", "r/nope", "nope*/x" };
      for(size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
         xstring id;
         ApiFsOperation done = run_glob(f, glob_params(patterns[i]), id);
         if(done.state != LFTP_API_FS_DONE || done.entry_count != 0)
            (void)fprintf(stderr, "glob '%s': state %d error %d entries %ld\n", patterns[i],
                          static_cast<int>(done.state), static_cast<int>(done.error_code), done.entry_count);
         assert(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK && done.entry_count == 0);
      }
   }
   remove_all(tree);
}

// The listing of a directory is cut by the backend at a limit it was given; when the
// operation's room has grown since (another operation released its results), the cut
// is still reported.
static void test_cut_is_reported_when_room_grows()
{
   xstring base, root, d;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(d, root, "d");
   make_dir(d);
   add_files(d, 600, "f");
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(root).ok());
   policy.Seal();
   xstring resolved;
   {
      LocalFsBackend probe(policy, root);
      assert(probe.Resolve("d", true, &resolved).ok());
   }
   const long long weight = static_cast<long long>(sizeof(ApiFsEntry)) + 2 * (static_cast<long long>(strlen("f000")) + 1);
   const long long cap = 1LL << 30;
   for(int kind = 0; kind < 2; kind++) {
      // another operation holds nearly the whole context: room for 300 entries, so that the
      // scan of 600 is still going on after the first tick (256 entries are read in one)
      const long long other = cap - 300 * weight;
      long long ctx = other;
      FsLimits lim = default_limits(0);
      FsOperation *op = 0;
      if(kind == 0) {
         FsListOperation *l = new FsListOperation(new LocalFsBackend(policy, root), "t1", "s1", lim, &ctx, cap);
         assert(l->Begin("d", resolved, false, false, false).ok());
         op = l;
      } else {
         FsWalkOperation *w = new FsWalkOperation(new LocalFsBackend(policy, root), LFTP_API_FS_FIND, "t1", "s1", lim,
                                                  &ctx, cap, -1, false);
         assert(w->BeginFind("d", resolved).ok());
         op = w;
      }
      op->Tick();
      assert(op->IsRunning());
      ctx -= other;   // it released its results: the room is large now
      for(int i = 0; i < 100 && op->IsRunning(); i++)
         op->Tick();
      assert(op->Info().state == LFTP_API_FS_DONE);
      assert(op->Info().truncated & LFTP_API_FS_TRUNC_MEMORY);
      assert(op->Info().entry_count > 250 && op->Info().entry_count < 600);
      delete op;
      assert(ctx == 0);
   }
   // a directory that holds exactly the entry limit is not cut (the walk counts the start too)
   for(int kind = 0; kind < 2; kind++) {
      long long ctx = 0;
      FsLimits lim = default_limits(0);
      lim.max_entries = kind == 0 ? 600 : 601;
      FsOperation *op = 0;
      if(kind == 0) {
         FsListOperation *l = new FsListOperation(new LocalFsBackend(policy, root), "t2", "s1", lim, &ctx, cap);
         assert(l->Begin("d", resolved, false, false, false).ok());
         op = l;
      } else {
         FsWalkOperation *w = new FsWalkOperation(new LocalFsBackend(policy, root), LFTP_API_FS_FIND, "t2", "s1", lim,
                                                  &ctx, cap, -1, false);
         assert(w->BeginFind("d", resolved).ok());
         op = w;
      }
      for(int i = 0; i < 100 && op->IsRunning(); i++)
         op->Tick();
      assert(op->Info().state == LFTP_API_FS_DONE && op->Info().truncated == 0 && op->Info().entry_count == lim.max_entries);
      delete op;
   }
   remove_all(base);
}

// The listing that a walk holds is charged to the context while it is held, and given back
// when the frame is popped, on cancel and on timeout, and when the operation is dropped.
static void test_walk_holds_and_releases_memory()
{
   const long long cap = 1LL << 30;
   const long long before = 5000;
   for(int how = 0; how < 4; how++) {
      ScriptBackend *be = new ScriptBackend;
      be->Add("/t", "big", FileInfo::DIRECTORY);
      for(int i = 0; i < 600; i++) {
         xstring name;
         name.setf("f%03d", i);
         be->Add("/t/big", name, FileInfo::NORMAL);
      }
      long long ctx = before;
      FsLimits lim = default_limits(0);
      FsWalkOperation *op = new FsWalkOperation(be, LFTP_API_FS_DU, "t1", "s1", lim, &ctx, cap, -1, false);
      assert(op->BeginDu("t", "/t", -1, false, false, 0, 0, 0).ok());
      // 600 entries take three ticks to go through: after one, two listings are held
      op->Tick();
      assert(op->IsRunning() && op->HeldBytes() > 0 && ctx == before + op->HeldBytes());
      if(how == 0) {
         for(int i = 0; i < 100 && op->IsRunning(); i++)
            op->Tick();
         assert(op->Info().state == LFTP_API_FS_DONE && op->HeldBytes() == 0);
      } else if(how == 1) {
         op->Cancel();
         assert(op->Info().state == LFTP_API_FS_CANCELLED);
      } else if(how == 2) {
         assert(op->CheckTimeout(fs_monotonic_ms() + lim.timeout_ms + 1000));
         assert(op->Info().state == LFTP_API_FS_FAILED && op->Info().error_code == LFTP_API_ERR_TIMEOUT);
      }
      if(how == 3) {
         delete op;   // dropped while it holds listings
         assert(ctx == before);
         continue;
      }
      assert(op->HeldBytes() == 0);
      // du reports the directories when they are complete: results so far are what is charged
      assert(ctx >= before);
      delete op;
      assert(ctx == before);
   }
   // a context that cannot hold the listing: a memory cut, nothing left held
   {
      ScriptBackend *be = new ScriptBackend;
      be->Add("/t", "big", FileInfo::DIRECTORY);
      for(int i = 0; i < 600; i++) {
         xstring name;
         name.setf("f%03d", i);
         be->Add("/t/big", name, FileInfo::NORMAL);
      }
      long long ctx = 0;
      FsLimits lim = default_limits(0);
      FsWalkOperation *op = new FsWalkOperation(be, LFTP_API_FS_FIND, "t1", "s1", lim, &ctx, 3000, -1, false);
      assert(op->BeginFind("t", "/t").ok());
      for(int i = 0; i < 100 && op->IsRunning(); i++)
         op->Tick();
      assert(op->Info().state == LFTP_API_FS_DONE && (op->Info().truncated & LFTP_API_FS_TRUNC_MEMORY));
      assert(op->HeldBytes() == 0);
      delete op;
      assert(ctx == 0);
   }
}

// A walk that runs out of time keeps what it has reported, says so, and holds nothing.
static void test_walk_timeout()
{
   xstring base, root;
   make_base(base);
   make_scan_tree(base, root);
   xstring big;
   join_path(big, root, "r/a");
   add_files(big, 600, "g");
   {
      FsFixture f(root);
      ApiFsOperation op;
      lftp_api_fs_find_params_t fp = find_params("r");
      fp.limits.timeout_ms = 1;
      assert(f.fs.StartFind(f.sid, fp, &op).ok());
      xstring id(S(op.op_id));
      struct timespec delay = { 0, 5L * 1000 * 1000 };
      nanosleep(&delay, 0);
      fs_step(f.fs);
      assert(f.fs.GetOperation(id, &op).ok());
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT);
      assert(f.fs.CancelOperation(id).code == LFTP_API_ERR_CONFLICT);
      assert(f.fs.ReleaseOperation(id).ok());
      // in the middle of a walk (synthetic time), the results so far stay
      long long ctx = 0;
      FsLimits lim = default_limits(0);
      FsWalkOperation *w = new FsWalkOperation(new LocalFsBackend(f.policy, root), LFTP_API_FS_FIND, "t1", "s1", lim, &ctx,
                                               1LL << 30, -1, false);
      xstring resolved;
      {
         LocalFsBackend probe(f.policy, root);
         assert(probe.Resolve("r", true, &resolved).ok());
      }
      assert(w->BeginFind("r", resolved).ok());
      long partial = 0;
      for(int i = 0; i < 1000 && partial < 10; i++) {
         w->Tick();
         partial = w->Info().entry_count;
      }
      assert(w->IsRunning() && partial >= 10);
      assert(w->CheckTimeout(fs_monotonic_ms() + lim.timeout_ms + 1000));
      assert(w->Info().state == LFTP_API_FS_FAILED && w->Info().error_code == LFTP_API_ERR_TIMEOUT);
      assert(w->Info().entry_count == partial && w->EntryCount() == partial && w->HeldBytes() == 0);
      delete w;
      assert(ctx == 0);
   }
   remove_all(base);
}

// ---------------------------------------------------------------------------
// cat on file: sessions
// ---------------------------------------------------------------------------

static lftp_api_fs_cat_params_t cat_params(const char *path, long long offset = 0, long long max_bytes = 0,
                                           bool allow_truncate = false)
{
   lftp_api_fs_cat_params_t p;
   memset(&p, 0, sizeof(p));
   p.path = path;
   p.offset = offset;
   p.max_bytes = max_bytes;
   p.allow_truncate = allow_truncate ? 1 : 0;
   return p;
}

static ApiFsOperation run_cat(FsFixture &f, const lftp_api_fs_cat_params_t &p, xstring &op_id)
{
   ApiFsOperation started;
   ApiStatus st = f.fs.StartCat(f.sid, p, &started);
   if(!st.ok())
      (void)fprintf(stderr, "StartCat failed: %d %s\n", static_cast<int>(st.code), S(st.message));
   assert(st.ok());
   assert(started.state == LFTP_API_FS_RUNNING && started.kind == LFTP_API_FS_CAT);
   op_id.set(S(started.op_id));
   return wait_op(f.fs, op_id);
}

// Bytes with NUL and CRLF in them: byte i of the pattern.
static void make_pattern(xstring &out, size_t n)
{
   static const char head[] = { 'a', 0, 'b', '\r', '\n', 'c', '\r', 0, '\n' };
   out.set("");
   out.get_space(n);   // filled in place: appending byte by byte is quadratic under a sanitizer
   char *b = out.get_non_const();
   for(size_t i = 0; i < n; i++)
      b[i] = i < sizeof(head) ? head[i] : static_cast<char>((i * 131 + i / 7) & 0xFF);
   out.set_length(n);
}

static void write_bytes(const xstring &path, const xstring &bytes)
{
   int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
   assert(fd >= 0);
   size_t done = 0;
   while(done < bytes.length()) {
      ssize_t n = write(fd, bytes.get() + done, bytes.length() - done);
      assert(n > 0);
      done += static_cast<size_t>(n);
   }
   assert(close(fd) == 0);
}

static bool same_bytes(const xstring &a, const xstring &b)
{
   return a.length() == b.length() && (a.length() == 0 || memcmp(a.get(), b.get(), a.length()) == 0);
}

// What ReadOperationData gives for the whole operation.
static void cat_data(FsFixture &f, const char *op_id, xstring &out, long long offset = 0, long long max = 0)
{
   assert(f.fs.ReadOperationData(op_id, offset, max, &out).ok());
}

static void check_cat_content(FsFixture &f, const lftp_api_fs_cat_params_t &p, const xstring &expected, int flags = 0)
{
   xstring id, got;
   ApiFsOperation op = run_cat(f, p, id);
   assert(op.state == LFTP_API_FS_DONE && op.error_code == LFTP_API_OK);
   assert(op.truncated == flags);
   assert(op.byte_count == static_cast<long long>(expected.length()));
   cat_data(f, id, got);
   assert(same_bytes(got, expected));
   assert(f.fs.ReleaseOperation(id).ok());
}

static void test_cat_content()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   xstring bytes, empty, expect;
   make_pattern(bytes, 1000);
   empty.set("");
   join_path(p, root, "data.bin");
   write_bytes(p, bytes);
   join_path(p, root, "empty");
   write_bytes(p, empty);
   join_path(p, root, "sub");
   make_dir(p);
   join_path(p, root, "sub/inner.bin");
   write_bytes(p, bytes);
   {
      FsFixture f(root);
      const int fds = count_open_descriptors();
      // the whole file, bytes untouched (NUL, CR and LF among them)
      assert(memchr(bytes.get(), 0, bytes.length()) && memchr(bytes.get(), '\r', bytes.length()));
      check_cat_content(f, cat_params("data.bin"), bytes);
      check_cat_content(f, cat_params("sub/inner.bin"), bytes);
      xstring abs;
      join_path(abs, root, "data.bin");
      check_cat_content(f, cat_params(abs), bytes);
      check_cat_content(f, cat_params("empty"), empty);
      // an offset in the middle, at the last byte, at the end and past it
      expect.nset(bytes.get() + 400, static_cast<int>(bytes.length()) - 400);
      check_cat_content(f, cat_params("data.bin", 400), expect);
      expect.nset(bytes.get() + 999, 1);
      check_cat_content(f, cat_params("data.bin", 999), expect);
      check_cat_content(f, cat_params("data.bin", 1000), empty);
      check_cat_content(f, cat_params("data.bin", 5000), empty);
      check_cat_content(f, cat_params("data.bin", (1LL << 62) + 5), empty);
      check_cat_content(f, cat_params("data.bin", 9000000000000000000LL), empty);
      check_cat_content(f, cat_params("empty", 3), empty);

      // exactly max_bytes is not a truncation; one byte more is an error
      check_cat_content(f, cat_params("data.bin", 0, 1000), bytes);
      xstring id, got;
      ApiFsOperation op = run_cat(f, cat_params("data.bin", 0, 999), id);
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
      assert(op.byte_count == 0 && op.truncated == 0);
      cat_data(f, id, got);
      assert(got.length() == 0);   // nothing of the file can be read
      assert(f.fs.ReleaseOperation(id).ok());
      // ... or the first max_bytes bytes with allow_truncate
      expect.nset(bytes.get(), 999);
      check_cat_content(f, cat_params("data.bin", 0, 999, true), expect, LFTP_API_FS_TRUNC_BYTES);
      expect.nset(bytes.get() + 400, 100);
      check_cat_content(f, cat_params("data.bin", 400, 100, true), expect, LFTP_API_FS_TRUNC_BYTES);
      expect.nset(bytes.get() + 400, 600);
      check_cat_content(f, cat_params("data.bin", 400, 600, true), expect);
      // the default limit is 1 MiB
      xstring big;
      make_pattern(big, 1024 * 1024 + 1);
      join_path(p, root, "big.bin");
      write_bytes(p, big);
      op = run_cat(f, cat_params("big.bin"), id);
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
      assert(f.fs.ReleaseOperation(id).ok());
      expect.nset(big.get(), 1024 * 1024);
      check_cat_content(f, cat_params("big.bin", 0, 0, true), expect, LFTP_API_FS_TRUNC_BYTES);
      check_cat_content(f, cat_params("big.bin", 0, 1024 * 1024 + 1), big);
      assert(count_open_descriptors() == fds);
   }
   remove_all(base);
}

static void test_cat_arguments()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "f");
   write_text(p, "hello");
   {
      FsFixture f(root);
      ApiFsOperation out;
      const long long mib16 = 16LL * 1024 * 1024;
      // above the maximum: PAYLOAD_TOO_LARGE; negative or missing: INVALID_ARGUMENT
      assert(f.fs.StartCat(f.sid, cat_params("f", 0, mib16 + 1), &out).code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
      assert(f.fs.StartCat(f.sid, cat_params("f", 0, 1LL << 40), &out).code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
      assert(f.fs.StartCat(f.sid, cat_params("f", 0, -1), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartCat(f.sid, cat_params("f", -1), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartCat(f.sid, cat_params(0), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartCat(f.sid, cat_params(""), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartCat(f.sid, cat_params("."), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartCat(f.sid, cat_params("f/"), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartCat(f.sid, cat_params("bm:x"), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartCat("", cat_params("f"), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartCat("nope", cat_params("f"), &out).code == LFTP_API_ERR_NOT_FOUND);
      lftp_api_fs_cat_params_t cp = cat_params("f");
      cp.timeout_ms = -1;
      assert(f.fs.StartCat(f.sid, cp, &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      // nothing was started
      assert(held_operations(f) == 0);
      // 16 MiB exactly is allowed
      xstring id;
      ApiFsOperation op = run_cat(f, cat_params("f", 0, mib16), id);
      assert(op.state == LFTP_API_FS_DONE && op.byte_count == 5);
      // ReadOperationData: offset and length, bad arguments, other kinds
      xstring got;
      assert(f.fs.ReadOperationData(id, 1, 3, &got).ok() && got.length() == 3 && !memcmp(got.get(), "ell", 3));
      assert(f.fs.ReadOperationData(id, 4, 100, &got).ok() && got.length() == 1 && got[0] == 'o');
      assert(f.fs.ReadOperationData(id, 5, 0, &got).ok() && got.length() == 0);
      assert(f.fs.ReadOperationData(id, 99, 0, &got).ok() && got.length() == 0);
      assert(f.fs.ReadOperationData(id, -1, 0, &got).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.ReadOperationData(id, 0, -1, &got).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.ReadOperationData(id, 0, 0, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.ReadOperationData("", 0, 0, &got).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.ReadOperationData("f999", 0, 0, &got).code == LFTP_API_ERR_NOT_FOUND);
      xstring list_id;
      run_list(f, list_params(0), list_id);
      got.set("stale");
      assert(f.fs.ReadOperationData(list_id, 0, 0, &got).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(got.length() == 0);
   }
   remove_all(base);
}

// A directory, a FIFO and the root are not regular files; the FIFO must not block.
static void test_cat_refuses_what_is_not_a_file()
{
   xstring base, root, p, fifo, outside;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "dir");
   make_dir(p);
   join_path(fifo, root, "fifo");
   assert(mkfifo(fifo, 0600) == 0);
   join_path(outside, base, "outside");
   write_text(outside, "outside");
   join_path(p, root, "link-out");
   make_link(outside, p);
   join_path(p, root, "real");
   write_text(p, "real file");
   join_path(p, root, "link-in");
   make_link("real", p);
   {
      FsFixture f(root);
      const int fds = count_open_descriptors();
      const char *const bad[] = { "dir", fifo.get(), root.get(), "fifo" };
      for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
         xstring id, got;
         ApiFsOperation op = run_cat(f, cat_params(bad[i]), id);
         assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_INVALID_ARGUMENT);
         cat_data(f, id, got);
         assert(got.length() == 0);
      }
      // a link out of the root is refused before anything is opened
      ApiFsOperation out;
      assert(f.fs.StartCat(f.sid, cat_params("link-out"), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartCat(f.sid, cat_params(outside), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartCat(f.sid, cat_params("../outside"), &out).code == LFTP_API_ERR_POLICY_DENIED);
      // a link to a file inside is followed, as `cat` does
      xstring want;
      want.set("real file");
      check_cat_content(f, cat_params("link-in"), want);
      // a missing file
      xstring id;
      ApiFsOperation op = run_cat(f, cat_params("missing"), id);
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_NOT_FOUND);
      assert(count_open_descriptors() == fds);
   }
   remove_all(base);
}

// Review focus 1: a file or a directory above it swapped for a symlink to a
// sentinel after the operation started; no byte of the sentinel can be read.
static void test_cat_swap()
{
   xstring base, root, outside, f_path, f_moved, d_path, d_moved, p, q;
   make_base(base);
   join_path(root, base, "root");
   join_path(outside, base, "outside");
   join_path(f_path, root, "file");
   join_path(f_moved, root, "file.moved");
   join_path(d_path, root, "d");
   join_path(d_moved, root, "d.moved");
   make_dir(root);
   make_dir(outside);
   write_text(f_path, "the real file");
   make_dir(d_path);
   join_path(p, d_path, "inner");
   write_text(p, "the real inner file");
   join_path(p, outside, "sentinel");
   write_text(p, "SENTINEL SECRET");
   join_path(q, outside, "inner");
   write_text(q, "SENTINEL SECRET TOO");
   {
      FsFixture f(root);
      const int fds = count_open_descriptors();
      for(int round = 0; round < 3; round++) {
         xstring id, got;
         ApiFsOperation op;
         assert(f.fs.StartCat(f.sid, cat_params("file"), &op).ok());
         id.set(S(op.op_id));
         rename_to(f_path, f_moved);
         make_link(p, f_path);   // file -> outside/sentinel
         op = wait_op(f.fs, id);
         assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_POLICY_DENIED);
         assert(op.byte_count == 0);
         cat_data(f, id, got);
         assert(got.length() == 0);
         assert(strstr(S(op.error_message), "SENTINEL") == 0);
         assert(f.fs.ReleaseOperation(id).ok());
         remove_name(f_path);
         rename_to(f_moved, f_path);
      }
      // swapped for a link to another file inside the root: refused as well
      {
         xstring id, got, other;
         join_path(other, root, "other");
         write_text(other, "another file in the root");
         ApiFsOperation op;
         assert(f.fs.StartCat(f.sid, cat_params("file"), &op).ok());
         id.set(S(op.op_id));
         rename_to(f_path, f_moved);
         make_link("other", f_path);
         op = wait_op(f.fs, id);
         assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_POLICY_DENIED);
         cat_data(f, id, got);
         assert(got.length() == 0);
         assert(f.fs.ReleaseOperation(id).ok());
         remove_name(f_path);
         rename_to(f_moved, f_path);
         remove_name(other);
      }
      // a directory on the way swapped for a link to a directory outside
      {
         xstring id, got;
         ApiFsOperation op;
         assert(f.fs.StartCat(f.sid, cat_params("d/inner"), &op).ok());
         id.set(S(op.op_id));
         rename_to(d_path, d_moved);
         make_link(outside, d_path);
         op = wait_op(f.fs, id);
         assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_POLICY_DENIED);
         cat_data(f, id, got);
         assert(got.length() == 0);
         assert(f.fs.ReleaseOperation(id).ok());
         remove_name(d_path);
         rename_to(d_moved, d_path);
      }
      // a file swapped for a FIFO: refused, and the loop does not block
      {
         xstring id, got;
         ApiFsOperation op;
         assert(f.fs.StartCat(f.sid, cat_params("file"), &op).ok());
         id.set(S(op.op_id));
         rename_to(f_path, f_moved);
         assert(mkfifo(f_path, 0600) == 0);
         op = wait_op(f.fs, id);
         assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_INVALID_ARGUMENT);
         assert(f.fs.ReleaseOperation(id).ok());
         remove_name(f_path);
         rename_to(f_moved, f_path);
      }
      assert(count_open_descriptors() == fds);
   }
   remove_all(base);
}

// A forked process swaps a file between itself and a link to a sentinel as fast
// as it can while cats run: every result is the real file or an error.
static void test_cat_swap_race()
{
   xstring base, root, outside, a, a_moved, a_link, p;
   make_base(base);
   join_path(root, base, "root");
   join_path(outside, base, "outside");
   join_path(a, root, "a");
   join_path(a_moved, root, "a.f");
   join_path(a_link, root, "a.l");
   make_dir(root);
   make_dir(outside);
   xstring real, secret;
   make_pattern(real, 3000);
   secret.set("SENTINEL SECRET ");
   for(int i = 0; i < 100; i++)
      secret.append("SENTINEL SECRET ");
   write_bytes(a, real);
   join_path(p, outside, "sentinel");
   write_bytes(p, secret);
   make_link(p, a_link);
   {
      FsFixture f(root);
      const int fds = count_open_descriptors();
      void (*old_abort)(int) = signal(SIGABRT, kill_swapper_on_abort);
      const pid_t parent = getpid();
      pid_t pid = fork();
      assert(pid >= 0);
      if(pid == 0)
         swapper_main(a, a_moved, a_link, parent);
      swapper_pid = pid;
      long ok = 0, denied = 0, not_found = 0, other_errors = 0, bad = 0;
      struct timespec t0;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      while(seconds_since(t0) < 2.0) {
         ApiFsOperation op;
         ApiStatus started = f.fs.StartCat(f.sid, cat_params("a"), &op);
         if(!started.ok()) {
            // the leaf was a link to the outside, or between two renames, when the path was checked
            if(started.code == LFTP_API_ERR_POLICY_DENIED)
               denied++;
            else if(started.code == LFTP_API_ERR_NOT_FOUND)
               not_found++;
            else
               bad++;
            continue;
         }
         xstring id, got;
         id.set(S(op.op_id));
         op = wait_op(f.fs, id);
         cat_data(f, id, got);
         if(op.state == LFTP_API_FS_DONE) {
            if(same_bytes(got, real))
               ok++;
            else
               bad++;
         } else if(op.state == LFTP_API_FS_FAILED) {
            if(got.length() != 0)
               bad++;
            if(op.error_code == LFTP_API_ERR_POLICY_DENIED)
               denied++;
            else if(op.error_code == LFTP_API_ERR_NOT_FOUND)
               not_found++;
            else
               other_errors++;
         } else {
            bad++;
         }
         assert(f.fs.ReleaseOperation(id).ok());
      }
      kill(pid, SIGKILL);
      int status = 0;
      pid_t waited = waitpid(pid, &status, 0);
      swapper_pid = -1;
      (void)signal(SIGABRT, old_abort);
      (void)fprintf(stderr, "cat swap race: real=%ld symlink=%ld missing=%ld other=%ld bad=%ld\n", ok, denied,
                    not_found, other_errors, bad);
      assert(waited == pid);
      assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
      assert(bad == 0);
      assert(ok > 0);
      assert(denied > 0);
      assert(count_open_descriptors() == fds);
   }
   remove_all(base);
}

// What was read can be read while the operation runs; a cancelled one keeps it,
// a failed one (timeout, too long) holds nothing, and every case frees its memory.
static void test_cat_progress_and_memory()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   xstring bytes;
   make_pattern(bytes, 200000);
   join_path(p, root, "f");
   write_bytes(p, bytes);
   {
      FsFixture f(root);
      const int fds = count_open_descriptors();
      xstring id, got;
      ApiFsOperation op;
      assert(f.fs.StartCat(f.sid, cat_params("f", 0, 1000000), &op).ok());
      id.set(S(op.op_id));
      long long last = 0;
      int ticks = 0;
      for(;;) {
         assert(f.fs.GetOperation(id, &op).ok());
         // what is held can be read at once, and is a prefix of the file
         cat_data(f, id, got);
         assert(static_cast<long long>(got.length()) == op.byte_count);
         assert(got.length() <= bytes.length() && !memcmp(got.get(), bytes.get(), got.length()));
         assert(op.byte_count >= last && op.byte_count - last <= 65536);   // one tick reads at most 64 KiB
         last = op.byte_count;
         if(op.state != LFTP_API_FS_RUNNING)
            break;
         fs_step(f.fs);
         ticks++;
         assert(ticks < 1000);
      }
      assert(op.state == LFTP_API_FS_DONE && op.byte_count == 200000 && ticks >= 3);
      assert(f.fs.ReleaseOperation(id).ok());

      // cancelled after the first tick: the bytes already read stay readable
      assert(f.fs.StartCat(f.sid, cat_params("f", 0, 1000000), &op).ok());
      id.set(S(op.op_id));
      fs_step(f.fs);
      fs_step(f.fs);
      assert(f.fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING && op.byte_count > 0);
      assert(f.fs.CancelOperation(id).ok());
      assert(f.fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      cat_data(f, id, got);
      assert(got.length() > 0 && static_cast<long long>(got.length()) == op.byte_count);
      assert(f.fs.ReleaseOperation(id).ok());
      assert(count_open_descriptors() == fds);

      // a timeout after some bytes: FAILED, and the bytes read so far stay readable
      lftp_api_fs_cat_params_t cp = cat_params("f", 0, 1000000);
      cp.timeout_ms = 400;
      assert(f.fs.StartCat(f.sid, cp, &op).ok());
      id.set(S(op.op_id));
      fs_step(f.fs);
      assert(f.fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING && op.byte_count > 0);
      usleep(600000);
      fs_step(f.fs);
      assert(f.fs.GetOperation(id, &op).ok());
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT && op.byte_count > 0);
      cat_data(f, id, got);
      assert(got.length() > 0 && static_cast<long long>(got.length()) == op.byte_count);
      assert(f.fs.ReleaseOperation(id).ok());
      assert(count_open_descriptors() == fds);
   }
   remove_all(base);
}

// The bytes a cat holds count against the operation's and the context's memory,
// and a failed one gives them back at once.
static void test_cat_memory_limits()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   xstring bytes, small;
   make_pattern(bytes, 70000);
   make_pattern(small, 50000);
   join_path(p, root, "f70");
   write_bytes(p, bytes);
   join_path(p, root, "f50");
   write_bytes(p, small);
   {
      // a failure frees what it held, before it is released: the same cat fits again
      FsFixture f(root, 100000);
      xstring id1, id2, got;
      ApiFsOperation op = run_cat(f, cat_params("f70", 0, 60000), id1);
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
      op = run_cat(f, cat_params("f50", 0, 60000), id2);
      assert(op.state == LFTP_API_FS_DONE && op.byte_count == 50000);   // 60000 + 50000 would not fit
      // the result holds the memory until it is released
      ApiFsOperation none;
      assert(f.fs.StartCat(f.sid, cat_params("f50", 0, 60000), &none).ok());   // 50000 of 100000 are free
      assert(f.fs.ReleaseOperation(id2).ok());
   }
   {
      // a timed-out cat keeps its bytes, and the memory they take, until it is released
      FsFixture f(root, 100000);
      xstring id1, id2, got;
      lftp_api_fs_cat_params_t cp = cat_params("f70", 0, 70000);
      cp.timeout_ms = 400;
      ApiFsOperation op;
      assert(f.fs.StartCat(f.sid, cp, &op).ok());
      id1.set(S(op.op_id));
      fs_step(f.fs);
      assert(f.fs.GetOperation(id1, &op).ok() && op.state == LFTP_API_FS_RUNNING && op.byte_count > 0);
      usleep(600000);
      fs_step(f.fs);
      assert(f.fs.GetOperation(id1, &op).ok());
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT && op.byte_count > 0);
      const long long held = op.byte_count;
      cat_data(f, id1, got);
      assert(static_cast<long long>(got.length()) == held && !memcmp(got.get(), bytes.get(), got.length()));
      // the bytes are still charged: 50000 more do not fit beside them
      op = run_cat(f, cat_params("f50", 0, 60000), id2);
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
      assert(f.fs.ReleaseOperation(id2).ok());
      assert(f.fs.GetOperation(id1, &op).ok() && op.byte_count == held);
      assert(f.fs.ReleaseOperation(id1).ok());
      op = run_cat(f, cat_params("f50", 0, 60000), id2);   // dropped: the memory is back
      assert(op.state == LFTP_API_FS_DONE && op.byte_count == 50000);
   }
   {
      // the context's memory is smaller than the file: an error, or a flagged cut
      FsFixture f(root, 40000);
      xstring id, got;
      ApiFsOperation op = run_cat(f, cat_params("f50", 0, 60000), id);
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
      cat_data(f, id, got);
      assert(got.length() == 0);
      assert(f.fs.ReleaseOperation(id).ok());
      op = run_cat(f, cat_params("f50", 0, 60000, true), id);
      assert(op.state == LFTP_API_FS_DONE && (op.truncated & LFTP_API_FS_TRUNC_MEMORY) && op.byte_count > 0
             && op.byte_count < 50000);
      cat_data(f, id, got);
      assert(static_cast<long long>(got.length()) == op.byte_count && !memcmp(got.get(), small.get(), got.length()));
   }
   {
      // exactly 16 MiB fits the default memory limit of an operation
      xstring big, id, got;
      make_pattern(big, static_cast<size_t>(16) << 20);
      join_path(p, root, "f16");
      write_bytes(p, big);
      FsFixture f(root);
      ApiFsOperation op = run_cat(f, cat_params("f16", 0, 16LL * 1024 * 1024), id);
      assert(op.state == LFTP_API_FS_DONE && op.byte_count == 16LL * 1024 * 1024 && op.truncated == 0);
      cat_data(f, id, got);
      assert(same_bytes(got, big));
   }
   remove_all(base);
}

// ---------------------------------------------------------------------------
// mkdir, rm, rmdir, mv, ln and chmod
// ---------------------------------------------------------------------------

static bool path_exists(const char *path)
{
   struct stat st;
   return lstat(path, &st) == 0;
}

static bool path_is_dir(const char *path)
{
   struct stat st;
   return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool path_is_link(const char *path)
{
   struct stat st;
   return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
}

static unsigned path_mode(const char *path)
{
   struct stat st;
   assert(lstat(path, &st) == 0);
   return static_cast<unsigned>(st.st_mode & 07777);
}

static void read_all(const char *path, xstring &out)
{
   out.set("");
   int fd = open(path, O_RDONLY);
   assert(fd >= 0);
   char buf[256];
   ssize_t n;
   while((n = read(fd, buf, sizeof(buf))) > 0)
      out.append(buf, static_cast<size_t>(n));
   assert(close(fd) == 0);
}

// root/name as a temporary string (valid until the next call of this kind).
static const char *under(const xstring &dir, const char *name)
{
   return xstring::get_tmp(dir.get()).append('/').append(name).get();
}

// The service with the policy confined to several roots, and a file: session in `cwd`.
struct RootsFixture {
   ApiPolicy policy;
   BookmarkAliasCacheService bm;
   SessionSlotService sessions;
   FilesystemService fs;
   xstring sid;
   RootsFixture(const char *const *roots, size_t count, const char *cwd)
      : bm(policy), sessions(policy, bm), fs(policy, sessions, FilesystemService::DefaultContextResultBytes())
   {
      assert(policy.ClearAllowedLocalDirs().ok());
      for(size_t i = 0; i < count; i++)
         assert(policy.AddAllowedLocalDir(roots[i]).ok());
      policy.Seal();
      xstring url;
      url.setf("file://%s", cwd);
      ApiSessionOpenParams p;
      p.url_or_host.set(url);
      ApiSessionInfo info;
      assert(sessions.OpenSession(p, &info).ok());
      sid.set(S(info.session_id));
   }
};

static ApiFsOperation finish_start(FilesystemService &fs, const ApiStatus &st, const ApiFsOperation &started,
                                   lftp_api_fs_op_kind_t kind)
{
   if(!st.ok())
      (void)fprintf(stderr, "Start failed: %d %s\n", static_cast<int>(st.code), S(st.message));
   assert(st.ok());
   assert(started.state == LFTP_API_FS_RUNNING && started.kind == kind);
   return wait_op(fs, S(started.op_id));
}

static lftp_api_fs_paths_params_t paths_params(const char *const *paths, size_t n, bool parents = false)
{
   lftp_api_fs_paths_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = n;
   p.parents = parents ? 1 : 0;
   return p;
}

static lftp_api_fs_rm_params_t rm_params(const char *const *paths, size_t n)
{
   lftp_api_fs_rm_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = n;
   return p;
}

static lftp_api_fs_chmod_params_t chmod_params(const char *const *paths, size_t n, const char *mode)
{
   lftp_api_fs_chmod_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = n;
   p.mode = mode;
   return p;
}

static lftp_api_fs_mv_params_t mv_params(const char *from, const char *to, bool overwrite = false)
{
   lftp_api_fs_mv_params_t p;
   memset(&p, 0, sizeof(p));
   p.from = from;
   p.to = to;
   p.overwrite = overwrite ? 1 : 0;
   return p;
}

static lftp_api_fs_ln_params_t ln_params(const char *target, const char *link_path, bool symbolic)
{
   lftp_api_fs_ln_params_t p;
   memset(&p, 0, sizeof(p));
   p.target = target;
   p.link_path = link_path;
   p.symbolic = symbolic ? 1 : 0;
   return p;
}

static ApiFsOperation run_mkdir(FilesystemService &fs, const char *sid, const char *path, bool parents = false)
{
   const char *paths[1] = { path };
   ApiFsOperation started;
   ApiStatus st = fs.StartMkdir(sid, paths_params(paths, 1, parents), &started);
   return finish_start(fs, st, started, LFTP_API_FS_MKDIR);
}

static ApiFsOperation run_rm(FilesystemService &fs, const char *sid, const char *path)
{
   const char *paths[1] = { path };
   ApiFsOperation started;
   ApiStatus st = fs.StartRm(sid, rm_params(paths, 1), &started);
   return finish_start(fs, st, started, LFTP_API_FS_RM);
}

static ApiFsOperation run_rmdir(FilesystemService &fs, const char *sid, const char *path)
{
   const char *paths[1] = { path };
   ApiFsOperation started;
   ApiStatus st = fs.StartRmdir(sid, paths_params(paths, 1), &started);
   return finish_start(fs, st, started, LFTP_API_FS_RMDIR);
}

static ApiFsOperation run_mv(FilesystemService &fs, const char *sid, const char *from, const char *to,
                             bool overwrite = false)
{
   ApiFsOperation started;
   ApiStatus st = fs.StartMv(sid, mv_params(from, to, overwrite), &started);
   return finish_start(fs, st, started, LFTP_API_FS_MV);
}

static ApiFsOperation run_ln(FilesystemService &fs, const char *sid, const char *target, const char *link_path,
                             bool symbolic)
{
   ApiFsOperation started;
   ApiStatus st = fs.StartLn(sid, ln_params(target, link_path, symbolic), &started);
   return finish_start(fs, st, started, LFTP_API_FS_LN);
}

static ApiFsOperation run_chmod(FilesystemService &fs, const char *sid, const char *path, const char *mode)
{
   const char *paths[1] = { path };
   ApiFsOperation started;
   ApiStatus st = fs.StartChmod(sid, chmod_params(paths, 1, mode), &started);
   return finish_start(fs, st, started, LFTP_API_FS_CHMOD);
}

static void expect_failed(const ApiFsOperation &op, lftp_api_err_t code, long ok, long failed)
{
   if(op.state != LFTP_API_FS_FAILED || op.error_code != code || op.items_ok != ok || op.items_failed != failed)
      (void)fprintf(stderr, "state %d error %d (want %d) ok %ld (want %ld) failed %ld (want %ld): %s\n",
                    static_cast<int>(op.state), static_cast<int>(op.error_code), static_cast<int>(code), op.items_ok,
                    ok, op.items_failed, failed, S(op.error_message));
   assert(op.state == LFTP_API_FS_FAILED && op.error_code == code);
   assert(op.items_ok == ok && op.items_failed == failed);
}

static void expect_done(const ApiFsOperation &op, long ok)
{
   if(op.state != LFTP_API_FS_DONE || op.items_ok != ok || op.items_failed != 0)
      (void)fprintf(stderr, "state %d error %d ok %ld (want %ld) failed %ld: %s\n", static_cast<int>(op.state),
                    static_cast<int>(op.error_code), op.items_ok, ok, op.items_failed, S(op.error_message));
   assert(op.state == LFTP_API_FS_DONE && op.error_code == LFTP_API_OK && op.items_ok == ok && op.items_failed == 0);
}

static void test_mutation_basics()
{
   xstring base, root, p, q;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "a");
   write_text(p, "alpha");
   join_path(p, root, "dir-empty");
   make_dir(p);
   join_path(p, root, "dir-full");
   make_dir(p);
   join_path(q, p, "inner");
   write_text(q, "x");
   join_path(p, root, "*");
   write_text(p, "star");
   join_path(p, root, "b1");
   write_text(p, "b1");
   join_path(p, root, "target-file");
   write_text(p, "sentinel");
   join_path(p, root, "link");
   make_link("target-file", p);
   {
      FsFixture f(root);
      const int fds = count_open_descriptors();
      // mkdir: a new directory; the same again is a conflict, and with parents it is not
      join_path(p, root, "new");
      expect_done(run_mkdir(f.fs, f.sid, "new"), 1);
      assert(path_is_dir(p));
      expect_failed(run_mkdir(f.fs, f.sid, "new"), LFTP_API_ERR_CONFLICT, 0, 1);
      expect_done(run_mkdir(f.fs, f.sid, "new", true), 1);
      expect_failed(run_mkdir(f.fs, f.sid, "a"), LFTP_API_ERR_CONFLICT, 0, 1);
      expect_failed(run_mkdir(f.fs, f.sid, "a", true), LFTP_API_ERR_CONFLICT, 0, 1);
      // a missing parent
      expect_failed(run_mkdir(f.fs, f.sid, "no/such/dir"), LFTP_API_ERR_NOT_FOUND, 0, 1);
      assert(!path_exists(under(root, "no")));
      expect_done(run_mkdir(f.fs, f.sid, "p/q/r", true), 1);
      assert(path_is_dir(under(root, "p/q/r")));
      expect_failed(run_mkdir(f.fs, f.sid, "a/under-a-file", true), LFTP_API_ERR_CONFLICT, 0, 1);
      // a symlink inside the operand is resolved once, at the start (design D3)
      join_path(p, root, "dir-link");
      make_link("dir-empty", p);
      expect_done(run_mkdir(f.fs, f.sid, "dir-link/x", true), 1);
      assert(path_is_dir(under(root, "dir-empty/x")));
      assert(rmdir(under(root, "dir-empty/x")) == 0);
      assert(unlink(under(root, "dir-link")) == 0);
      // two operands
      {
         const char *two[2] = { "t1", "t2" };
         ApiFsOperation started;
         ApiStatus st = f.fs.StartMkdir(f.sid, paths_params(two, 2), &started);
         expect_done(finish_start(f.fs, st, started, LFTP_API_FS_MKDIR), 2);
      }

      // rm: a file; a directory is refused and stays
      expect_done(run_rm(f.fs, f.sid, "b1"), 1);
      assert(!path_exists(under(root, "b1")));
      expect_failed(run_rm(f.fs, f.sid, "dir-empty"), LFTP_API_ERR_INVALID_ARGUMENT, 0, 1);
      assert(path_is_dir(under(root, "dir-empty")));
      // a file named "*": wildcards are not expanded (patterns = 0)
      expect_done(run_rm(f.fs, f.sid, "*"), 1);
      assert(!path_exists(under(root, "*")));
      assert(path_exists(under(root, "a")));
      // a symlink: the link goes, the target stays
      expect_done(run_rm(f.fs, f.sid, "link"), 1);
      assert(!path_exists(under(root, "link")));
      xstring text;
      read_all(under(root, "target-file"), text);
      assert(!strcmp(text, "sentinel"));

      // rmdir: a file is refused, a directory with content is a conflict
      expect_failed(run_rmdir(f.fs, f.sid, "a"), LFTP_API_ERR_INVALID_ARGUMENT, 0, 1);
      expect_failed(run_rmdir(f.fs, f.sid, "dir-full"), LFTP_API_ERR_CONFLICT, 0, 1);
      assert(path_exists(under(root, "dir-full/inner")));
      expect_done(run_rmdir(f.fs, f.sid, "dir-empty"), 1);
      assert(!path_exists(under(root, "dir-empty")));
      // a symlink to a directory is not a directory to rmdir
      join_path(p, root, "dl");
      make_link("dir-full", p);
      expect_failed(run_rmdir(f.fs, f.sid, "dl"), LFTP_API_ERR_INVALID_ARGUMENT, 0, 1);
      assert(path_is_link(p));
      // a path with a trailing slash
      expect_done(run_rmdir(f.fs, f.sid, "t1/"), 1);
      assert(!path_exists(under(root, "t1")));

      // mv, ln and chmod leave the same kind of record
      expect_done(run_mv(f.fs, f.sid, "a", "a2"), 1);
      assert(!path_exists(under(root, "a")) && path_exists(under(root, "a2")));
      expect_done(run_ln(f.fs, f.sid, "a2", "hard", false), 1);
      expect_done(run_chmod(f.fs, f.sid, "a2", "600"), 1);
      assert(count_open_descriptors() == fds);
   }
   remove_all(base);
}

static void test_partial_failure()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "ok1");
   write_text(p, "1");
   join_path(p, root, "ok2");
   write_text(p, "2");
   {
      FsFixture f(root);
      const char *paths[3] = { "ok1", "missing", "ok2" };
      ApiFsOperation started;
      ApiStatus st = f.fs.StartRm(f.sid, rm_params(paths, 3), &started);
      ApiFsOperation op = finish_start(f.fs, st, started, LFTP_API_FS_RM);
      expect_failed(op, LFTP_API_ERR_NOT_FOUND, 2, 1);
      xarray_p<ApiFsItemError> &errs = error_scratch();
      assert(f.fs.GetItemErrors(S(op.op_id), errs).ok());
      assert(errs.count() == 1);
      assert(!strcmp(S(errs[0]->path), "missing") && errs[0]->code == LFTP_API_ERR_NOT_FOUND);
      assert(errs[0]->sys_errno == ENOENT);
      assert(!path_exists(under(root, "ok1")));
      assert(!path_exists(under(root, "ok2")));
   }
   remove_all(base);
}

// Every value that rm, rmdir, chmod and the source of mv refuse (design D6): the
// Start call fails, and no operation exists.
static void check_refused(FilesystemService &fs, const char *sid, const char *target, const char *what)
{
   const char *paths[1] = { target };
   ApiFsOperation out;
   ApiStatus st[4];
   st[0] = fs.StartRm(sid, rm_params(paths, 1), &out);
   st[1] = fs.StartRmdir(sid, paths_params(paths, 1), &out);
   st[2] = fs.StartChmod(sid, chmod_params(paths, 1, "700"), &out);
   st[3] = fs.StartMv(sid, mv_params(target, "moved-away"), &out);
   for(int i = 0; i < 4; i++) {
      if(st[i].code != LFTP_API_ERR_INVALID_ARGUMENT)
         (void)fprintf(stderr, "%s '%s' (call %d): code %d: %s\n", what, target, i, static_cast<int>(st[i].code),
                       S(st[i].message));
      assert(st[i].code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   xarray_p<ApiFsOperation> &list = operation_scratch();
   assert(fs.ListOperations(list).ok());
   assert(list.count() == 0);
}

static void test_refused_targets()
{
   xstring base, root, home, sub, p, dotdot_home, sub_dotdot;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(home, root, "home");
   make_dir(home);
   join_path(sub, root, "sub");
   make_dir(sub);
   join_path(p, sub, "keep");
   write_text(p, "k");
   join_path(p, home, "keep");
   write_text(p, "k");
   join_path(dotdot_home, root, "sub/../home");
   join_path(sub_dotdot, root, "sub/..");
   {
      // the folder is added first: one above the home is refused
      FsFixture f(root);
      HomeGuard hg(home);
      // a second session whose directory is `sub`
      xstring sub_sid;
      f.OpenFileSession(sub, sub_sid);
      const char *refused[] = {
         "", "/", "//", ".", "./", "~", "~/", "~user", "~root/x", "..", "../home", "a/../b", "sub/..",
         root.get(), home.get(), base.get(), "/tmp", dotdot_home.get(), sub_dotdot.get()
      };
      for(size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
         check_refused(f.fs, f.sid, refused[i], "root session");
         check_refused(f.fs, sub_sid, refused[i], "sub session");
      }
      // the home by a relative name from the session in `root`; the other session's own directory
      check_refused(f.fs, f.sid, "home", "relative home");
      check_refused(f.fs, f.sid, "./home", "relative home");
      check_refused(f.fs, sub_sid, sub, "own directory");
      assert(path_exists(under(sub, "keep")));
      assert(path_exists(under(home, "keep")));
      // what is below them is fine
      expect_done(run_rm(f.fs, sub_sid, "keep"), 1);
      expect_done(run_rm(f.fs, f.sid, "home/keep"), 1);
   }
   remove_all(base);
}

// Allowed directories are refused by their absolute path, nested ones too, and so
// are the ancestors of a nested one.
static void test_refused_roots()
{
   xstring base, a, b, outer, mid, inner_root, work, p;
   make_base(base);
   join_path(a, base, "a");
   make_dir(a);
   join_path(b, base, "b");
   make_dir(b);
   join_path(outer, base, "outer");
   make_dir(outer);
   join_path(mid, outer, "mid");
   make_dir(mid);
   join_path(inner_root, mid, "deep");
   make_dir(inner_root);
   join_path(work, outer, "work");
   make_dir(work);
   join_path(p, inner_root, "keep");
   write_text(p, "k");
   {
      HomeGuard hg("/nonexistent-home");
      const char *roots[] = { a.get(), b.get(), outer.get(), inner_root.get() };
      RootsFixture f(roots, 4, work);
      check_refused(f.fs, f.sid, a, "other root");
      check_refused(f.fs, f.sid, b, "other root");
      check_refused(f.fs, f.sid, outer, "outer root");
      check_refused(f.fs, f.sid, inner_root, "nested root");
      // an ancestor of the nested root, which is no root itself
      check_refused(f.fs, f.sid, mid, "ancestor of a nested root");
      assert(path_exists(under(inner_root, "keep")));
      // what is below a nested root is not a root
      expect_done(run_rm(f.fs, f.sid, under(inner_root, "keep")), 1);
      join_path(p, mid, "x");
      write_text(p, "x");
      expect_done(run_rm(f.fs, f.sid, p), 1);
   }
   remove_all(base);
}

// A symlinked $HOME is refused under both of its names, for every call that must
// protect the home; and an unset HOME makes "~" unusable but nothing else.
static void test_symlinked_home()
{
   xstring base, root, real, link, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(real, root, "realhome");
   make_dir(real);
   join_path(p, real, "keep");
   write_text(p, "k");
   join_path(link, root, "homelink");
   make_link("realhome", link);
   {
      // the folder is added first: one above the home is refused
      FsFixture f(root);
      HomeGuard hg(link);
      // as typed (the link itself) and canonical (the directory), absolute and relative
      const char *names[] = { link.get(), real.get(), "homelink", "realhome", "./homelink", "./realhome", "~", "~/" };
      for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
         check_refused(f.fs, f.sid, names[i], "symlinked home");
      assert(path_exists(under(real, "keep")));
      assert(path_is_link(link) && path_is_dir(real));
      // what is below the home is fine, by either name
      expect_done(run_rm(f.fs, f.sid, "homelink/keep"), 1);
   }
   {
      // no HOME at all: "~" is refused as it is, a name below it cannot be placed
      // (CONFLICT, final on a local session), a plain name can
      HomeGuard hg(0);
      FsFixture f(root);
      const char *paths[1] = { "~" };
      ApiFsOperation out;
      assert(f.fs.StartRm(f.sid, rm_params(paths, 1), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      paths[0] = "~/x";
      assert(f.fs.StartRm(f.sid, rm_params(paths, 1), &out).code == LFTP_API_ERR_CONFLICT);
      join_path(p, root, "plain");
      write_text(p, "p");
      expect_done(run_rm(f.fs, f.sid, "plain"), 1);
   }
   remove_all(base);
}

// A folder given through a link works under both names: the folder itself and what
// is below it; the folder itself cannot be changed by either.
static void test_root_through_link()
{
   xstring base, root, home, link, other, p;
   make_base(base);
   join_path(root, base, "data");
   make_dir(root);
   join_path(home, base, "home");
   make_dir(home);
   join_path(link, home, "data");
   make_link(root, link);
   join_path(other, home, "other");
   make_link(root, other);
   join_path(p, root, "sub");
   make_dir(p);
   join_path(p, root, "f");
   write_text(p, "f");
   join_path(p, root, "g");
   write_text(p, "g");
   {
      const char *roots[] = { link.get() };
      RootsFixture f(roots, 1, link);
      // first: it asks that no operation is held
      check_refused(f.fs, f.sid, link, "a folder by its given name");
      check_refused(f.fs, f.sid, root, "a folder by its real name");
      assert(path_is_link(link) && path_is_dir(root));
      const char *names[] = { link.get(), root.get() };
      for(int i = 0; i < 2; i++) {
         xstring op_id;
         ApiFsOperation started;
         ApiStatus st = f.fs.StartList(f.sid, list_params(names[i]), &started);
         if(!st.ok())
            (void)fprintf(stderr, "list %s: %s\n", names[i], S(st.message));
         assert(st.ok());
         ApiFsOperation op = wait_op(f.fs, S(started.op_id));
         assert(op.state == LFTP_API_FS_DONE);
         xarray_p<ApiFsEntry> &listed = entry_scratch();
         assert(f.fs.GetEntries(S(started.op_id), 0, 0, listed).ok());
         assert(find_entry(listed, "f") != 0);
         st = f.fs.StartList(f.sid, list_params(names[i], true), &started);
         assert(st.ok());
         op = wait_op(f.fs, S(started.op_id));
         assert(op.state == LFTP_API_FS_DONE);
         assert(f.fs.GetEntries(S(started.op_id), 0, 0, listed).ok());
         assert(listed.count() == 1);
      }
      // entries directly below it, by either name
      expect_done(run_rm(f.fs, f.sid, under(link, "f")), 1);
      assert(!path_exists(under(root, "f")));
      expect_done(run_mv(f.fs, f.sid, under(link, "g"), under(root, "sub/g")), 1);
      assert(path_exists(under(root, "sub/g")));
      expect_done(run_mkdir(f.fs, f.sid, under(link, "made")), 1);
      assert(path_is_dir(under(root, "made")));
      // a link to the folder which nobody added is outside
      ApiFsOperation out;
      assert(f.fs.StartList(f.sid, list_params(other), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartList(f.sid, list_params(other, true), &out).code == LFTP_API_ERR_POLICY_DENIED);
      const char *paths[1] = { other.get() };
      assert(f.fs.StartRm(f.sid, rm_params(paths, 1), &out).code == LFTP_API_ERR_POLICY_DENIED);
   }
   remove_all(base);
}

static void test_mv_and_ln_targets()
{
   xstring base, root, outside, p, q, text;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(outside, base, "outside");
   write_text(outside, "outside");
   join_path(p, root, "x");
   write_text(p, "x-content");
   join_path(p, root, "y");
   write_text(p, "y-content");
   join_path(p, root, "d");
   make_dir(p);
   join_path(p, root, "d2");
   make_dir(p);
   join_path(p, root, "sl");
   make_link("x", p);
   {
      FsFixture f(root);
      // an existing target is a conflict and nothing moves
      expect_failed(run_mv(f.fs, f.sid, "x", "y"), LFTP_API_ERR_CONFLICT, 0, 1);
      read_all(under(root, "y"), text);
      assert(path_exists(under(root, "x")) && !strcmp(text, "y-content"));
      // overwrite replaces a file ...
      expect_done(run_mv(f.fs, f.sid, "x", "y", true), 1);
      read_all(under(root, "y"), text);
      assert(!path_exists(under(root, "x")) && !strcmp(text, "x-content"));
      // ... and never a directory or a symlink
      join_path(p, root, "z");
      write_text(p, "z-content");
      expect_failed(run_mv(f.fs, f.sid, "z", "d", true), LFTP_API_ERR_CONFLICT, 0, 1);
      expect_failed(run_mv(f.fs, f.sid, "z", "sl", true), LFTP_API_ERR_CONFLICT, 0, 1);
      assert(path_exists(p) && path_is_dir(under(root, "d")));
      assert(path_is_link(under(root, "sl")));
      // a directory is not replaced by a directory either
      expect_failed(run_mv(f.fs, f.sid, "d", "d2", true), LFTP_API_ERR_CONFLICT, 0, 1);
      // a trailing slash appends the name of the source
      expect_done(run_mv(f.fs, f.sid, "z", "d/"), 1);
      assert(path_exists(under(root, "d/z")));
      expect_done(run_mv(f.fs, f.sid, "d/z", "./"), 1);
      assert(path_exists(under(root, "z")));
      // a directory that is not there, a source that is not there
      expect_failed(run_mv(f.fs, f.sid, "z", "nodir/"), LFTP_API_ERR_NOT_FOUND, 0, 1);
      expect_failed(run_mv(f.fs, f.sid, "nothing", "elsewhere"), LFTP_API_ERR_NOT_FOUND, 0, 1);
      // outside the allowed directory, and arguments that are no names
      ApiFsOperation out;
      assert(f.fs.StartMv(f.sid, mv_params("z", outside), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartMv(f.sid, mv_params(outside, "z2"), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartMv(f.sid, mv_params("z", "../z2"), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartMv(f.sid, mv_params("z", ""), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartMv(f.sid, mv_params("z", "."), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartMv(f.sid, mv_params("z", "d/.."), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      read_all(outside, text);
      assert(!strcmp(text, "outside"));

      // symbolic links: relative and absolute-inside targets are fine
      expect_done(run_ln(f.fs, f.sid, "z", "ls1", true), 1);
      char buf[64];
      ssize_t n = readlink(under(root, "ls1"), buf, sizeof(buf) - 1);
      assert(n == 1 && buf[0] == 'z');
      expect_done(run_ln(f.fs, f.sid, under(root, "z"), "ls2", true), 1);
      assert(path_is_link(under(root, "ls2")));
      // a target that leaves the allowed directory is refused, before anything is made
      assert(f.fs.StartLn(f.sid, ln_params("../out", "bad1", true), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartLn(f.sid, ln_params("/etc/passwd", "bad2", true), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartLn(f.sid, ln_params(outside, "bad3", true), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartLn(f.sid, ln_params("d/../../out", "bad4", true), &out).code == LFTP_API_ERR_POLICY_DENIED);
      // ... and so is a hard link to a file outside
      assert(f.fs.StartLn(f.sid, ln_params(outside, "bad5", false), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartLn(f.sid, ln_params("../outside", "bad6", false), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartLn(f.sid, ln_params("z", "../bad7", true), &out).code == LFTP_API_ERR_POLICY_DENIED);
      static const char *const bad[] = { "bad1", "bad2", "bad3", "bad4", "bad5", "bad6" };
      for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
         assert(!path_exists(under(root, bad[i])));
      // a hard link inside shares the file
      expect_done(run_ln(f.fs, f.sid, "z", "hard", false), 1);
      struct stat s1, s2;
      join_path(p, root, "z");
      join_path(q, root, "hard");
      assert(stat(p, &s1) == 0 && stat(q, &s2) == 0);
      assert(s1.st_ino == s2.st_ino && s1.st_nlink == 2);
      // a link name that is taken, a missing source
      expect_failed(run_ln(f.fs, f.sid, "z", "hard", false), LFTP_API_ERR_CONFLICT, 0, 1);
      expect_failed(run_ln(f.fs, f.sid, "z", "ls1", true), LFTP_API_ERR_CONFLICT, 0, 1);
      expect_failed(run_ln(f.fs, f.sid, "nothing", "hard2", false), LFTP_API_ERR_NOT_FOUND, 0, 1);
      assert(f.fs.StartLn(f.sid, ln_params("", "x", true), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartLn(f.sid, ln_params("x", "", true), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   remove_all(base);
}

static void test_chmod_modes()
{
   xstring base, root, p, q;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "f");
   write_text(p, "f");
   assert(chmod(p, 0600) == 0);
   join_path(q, root, "dir");
   make_dir(q);
   join_path(q, root, "lnk");
   make_link("f", q);
   {
      FsFixture f(root);
      expect_done(run_chmod(f.fs, f.sid, "f", "644"), 1);
      assert(path_mode(p) == 0644);
      expect_done(run_chmod(f.fs, f.sid, "f", "u+x"), 1);
      assert(path_mode(p) == 0744);
      expect_done(run_chmod(f.fs, f.sid, "f", "go-rwx"), 1);
      assert(path_mode(p) == 0700);
      expect_done(run_chmod(f.fs, f.sid, "f", "u=rw,g=r,o="), 1);
      assert(path_mode(p) == 0640);
      join_path(q, root, "dir");
      expect_done(run_chmod(f.fs, f.sid, "dir", "750"), 1);
      assert(path_mode(q) == 0750);
      // bad strings and forbidden bits are refused before anything is touched
      const char *paths[1] = { "f" };
      lftp_api_fs_chmod_params_t cp = chmod_params(paths, 1, 0);
      ApiFsOperation out;
      static const char *const invalid[] = { "zzz", "", "888", "u+q", "9" };
      for(size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
         cp.mode = invalid[i];
         assert(f.fs.StartChmod(f.sid, cp, &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      }
      cp.mode = 0;
      assert(f.fs.StartChmod(f.sid, cp, &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      static const char *const special[] = { "4755", "2755", "6755", "u+s", "g+s", "a+s", "u=rwxs", "04000" };
      for(size_t i = 0; i < sizeof(special) / sizeof(special[0]); i++) {
         cp.mode = special[i];
         ApiStatus st = f.fs.StartChmod(f.sid, cp, &out);
         if(st.code != LFTP_API_ERR_POLICY_DENIED)
            (void)fprintf(stderr, "mode %s: code %d\n", special[i], static_cast<int>(st.code));
         assert(st.code == LFTP_API_ERR_POLICY_DENIED);
      }
      assert(path_mode(p) == 0640);
      // the sticky bit is allowed; a setuid bit that is there can be removed, and a
      // relative mode that leaves it alone is not refused
      expect_done(run_chmod(f.fs, f.sid, "f", "1755"), 1);
      assert(path_mode(p) == 01755);
      assert(chmod(p, 04755) == 0);
      expect_done(run_chmod(f.fs, f.sid, "f", "u-x"), 1);
      assert(path_mode(p) == 04655);
      expect_done(run_chmod(f.fs, f.sid, "f", "a-s"), 1);
      assert(path_mode(p) == 0655);
      // a symbolic link: its target is not changed
      assert(chmod(p, 0640) == 0);
      expect_failed(run_chmod(f.fs, f.sid, "lnk", "777"), LFTP_API_ERR_INVALID_ARGUMENT, 0, 1);
      assert(path_mode(p) == 0640);
      expect_failed(run_chmod(f.fs, f.sid, "lnk", "u+x"), LFTP_API_ERR_INVALID_ARGUMENT, 0, 1);
      assert(path_mode(p) == 0640);
      expect_failed(run_chmod(f.fs, f.sid, "missing", "644"), LFTP_API_ERR_NOT_FOUND, 0, 1);

   }
   remove_all(base);
}

// A relative chmod works out the new mode from one look at the file and applies it with a second
// one. A file swapped in between must not become setuid or setgid: the backend compares the bits it
// is asked to set with the file it has open, and changes that same file.
static void test_chmod_special_bits_swap()
{
   xstring base, root, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(p, root, "f");
   write_text(p, "f");
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(root).ok());
   policy.Seal();
   {
      LocalFsBackend be(policy, root);
      FsMutation m;
      m.kind = FsMutation::CHANGE_MODE;
      m.path.set(p);
      ApiStatus err;
      // the mode was worked out for a file that had the bit; the file in place has not
      static const mode_t asked[] = { 04755, 02755, 06755, 04000, 02770 };
      for(size_t i = 0; i < sizeof(asked) / sizeof(asked[0]); i++) {
         assert(chmod(p, 0644) == 0);
         m.mode = asked[i];
         assert(be.StartMutation(m).ok());
         assert(run_poll(be, &err) == FS_FAILED && err.code == LFTP_API_ERR_POLICY_DENIED);
         assert(path_mode(p) == 0644);
      }
      // only the bit that is new is refused: a file that has setuid takes the same mode again
      assert(chmod(p, 0644) == 0);
      m.mode = 04755;
      assert(chmod(p, 02644) == 0);
      assert(be.StartMutation(m).ok());
      assert(run_poll(be, &err) == FS_FAILED && err.code == LFTP_API_ERR_POLICY_DENIED);
      assert(path_mode(p) == 02644);
      assert(chmod(p, 04755) == 0);
      m.mode = 04775;
      assert(be.StartMutation(m).ok());
      assert(run_poll(be, &err) == FS_READY);
      assert(path_mode(p) == 04775);
      m.mode = 0644;   // taking the bits away, and the sticky bit, need no check
      assert(be.StartMutation(m).ok());
      assert(run_poll(be, &err) == FS_READY);
      assert(path_mode(p) == 0644);
      m.mode = 01755;
      assert(be.StartMutation(m).ok());
      assert(run_poll(be, &err) == FS_READY);
      assert(path_mode(p) == 01755);
      // a symlink in place of the file is still refused
      xstring q;
      join_path(q, root, "lnk");
      make_link("f", q);
      assert(chmod(p, 0644) == 0);
      m.path.set(q);
      m.mode = 04755;
      assert(be.StartMutation(m).ok());
      assert(run_poll(be, &err) == FS_FAILED && err.code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(path_mode(p) == 0644);
   }
   // through the service: a relative mode on a file that is setuid already
   {
      FsFixture f(root);
      assert(chmod(p, 04755) == 0);
      expect_done(run_chmod(f.fs, f.sid, "f", "g+w"), 1);
      assert(path_mode(p) == 04775);
   }
   remove_all(base);
}

// A directory above the target swapped for a symlink to a sentinel after the
// operation started: the sentinel is not touched (design D3, review focus 1).
static void test_mutation_swap()
{
   static const char *const kinds[] = { "rm", "rmdir", "mv-source", "mv-target", "ln-symbolic", "ln-hard", "chmod",
                                        "mkdir", "mkdir-parents" };
   for(size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
      xstring base, root, d, moved, sentinel, p;
      make_base(base);
      join_path(root, base, "root");
      make_dir(root);
      join_path(d, root, "d");
      make_dir(d);
      join_path(moved, root, "d.real");
      join_path(sentinel, base, "sentinel");
      make_dir(sentinel);
      // the same names on both sides: what a stray call would hit
      join_path(p, d, "victim");
      write_text(p, "inside");
      join_path(p, d, "vdir");
      make_dir(p);
      join_path(p, sentinel, "victim");
      write_text(p, "sentinel");
      assert(chmod(p, 0600) == 0);
      join_path(p, sentinel, "vdir");
      make_dir(p);
      {
         FsFixture f(root);
         ApiFsOperation started;
         ApiStatus st;
         const char *one[1];
         switch(k) {
         case 0:
            one[0] = "d/victim";
            st = f.fs.StartRm(f.sid, rm_params(one, 1), &started);
            break;
         case 1:
            one[0] = "d/vdir";
            st = f.fs.StartRmdir(f.sid, paths_params(one, 1), &started);
            break;
         case 2:
            st = f.fs.StartMv(f.sid, mv_params("d/victim", "moved"), &started);
            break;
         case 3:
            st = f.fs.StartMv(f.sid, mv_params("d/victim", "d/renamed"), &started);
            break;
         case 4:
            st = f.fs.StartLn(f.sid, ln_params("victim", "d/newlink", true), &started);
            break;
         case 5:
            st = f.fs.StartLn(f.sid, ln_params("d/victim", "d/hard", false), &started);
            break;
         case 6:
            one[0] = "d/victim";
            st = f.fs.StartChmod(f.sid, chmod_params(one, 1, "777"), &started);
            break;
         case 7:
            one[0] = "d/newdir";
            st = f.fs.StartMkdir(f.sid, paths_params(one, 1), &started);
            break;
         default:
            one[0] = "d/sub/newdir";
            st = f.fs.StartMkdir(f.sid, paths_params(one, 1, true), &started);
            break;
         }
         assert(st.ok());
         // the swap, between Start and the first tick
         rename_to(d, moved);
         make_link(sentinel, d);
         ApiFsOperation op = wait_op(f.fs, S(started.op_id));
         if(op.state != LFTP_API_FS_FAILED || op.error_code != LFTP_API_ERR_POLICY_DENIED)
            (void)fprintf(stderr, "%s: state %d error %d: %s\n", kinds[k], static_cast<int>(op.state),
                          static_cast<int>(op.error_code), S(op.error_message));
         assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_POLICY_DENIED);
         assert(op.items_ok == 0);
      }
      // the sentinel is as it was
      xstring text;
      read_all(under(sentinel, "victim"), text);
      assert(!strcmp(text, "sentinel") && path_mode(under(sentinel, "victim")) == 0600);
      assert(path_is_dir(under(sentinel, "vdir")));
      static const char *const never[] = { "renamed", "newlink", "hard", "newdir", "sub" };
      for(size_t i = 0; i < sizeof(never) / sizeof(never[0]); i++)
         assert(!path_exists(under(sentinel, never[i])));
      assert(!path_exists(under(base, "moved")));
      remove_all(base);
   }
}

// The same swap on the way to the target only: the source is found, the target's parent
// is not followed. The backend is driven by itself, so that nothing looks before.
static void test_mutation_swap_target_walk()
{
   static const FsMutation::kind_t kinds[] = { FsMutation::RENAME, FsMutation::HARD_LINK, FsMutation::SYM_LINK };
   for(size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
      xstring base, root, d, moved, sentinel, src, to;
      make_base(base);
      join_path(root, base, "root");
      make_dir(root);
      join_path(d, root, "d");
      make_dir(d);
      join_path(moved, root, "d.real");
      join_path(sentinel, base, "sentinel");
      make_dir(sentinel);
      join_path(src, root, "src");
      write_text(src, "inside");
      join_path(to, d, "new");
      ApiPolicy policy;
      assert(policy.ClearAllowedLocalDirs().ok());
      assert(policy.AddAllowedLocalDir(root).ok());
      policy.Seal();
      {
         LocalFsBackend be(policy, root);
         FsMutation m;
         m.kind = kinds[k];
         m.path.set(kinds[k] == FsMutation::SYM_LINK ? "src" : src.get());
         m.path2.set(to);
         assert(be.StartMutation(m).ok());
         rename_to(d, moved);
         make_link(sentinel, d);
         ApiStatus err;
         assert(be.Poll(&err) == FS_FAILED && err.code == LFTP_API_ERR_POLICY_DENIED);
      }
      assert(path_exists(src) && !path_exists(under(sentinel, "new")) && !path_exists(under(moved, "new")));
      remove_all(base);
   }
}

static ApiFsOperation chmod_one(FsFixture &f, const char *path, const char *mode)
{
   const char *one[1] = { path };
   ApiFsOperation started;
   assert(f.fs.StartChmod(f.sid, chmod_params(one, 1, mode), &started).ok());
   return wait_op(f.fs, S(started.op_id));
}

static void test_chmod_without_nofollow_support()
{
   xstring base, root, sentinel, file, dir, swap;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(file, root, "f");
   write_text(file, "f");
   assert(chmod(file, 0600) == 0);
   join_path(dir, root, "dd");
   make_dir(dir);
   join_path(swap, root, "swap");
   write_text(swap, "s");
   join_path(sentinel, base, "sentinel");
   write_text(sentinel, "s");
   assert(chmod(sentinel, 0600) == 0);
   {
      FsFixture f(root);
      chmod_refuses_nofollow = true;
      assert(chmod_one(f, "f", "640").state == LFTP_API_FS_DONE && path_mode(file) == 0640);
      assert(chmod_one(f, "dd", "750").state == LFTP_API_FS_DONE && path_mode(dir) == 0750);
      assert(chmod_refusals == 2);
      // a link that appears at the name is not followed
      chmod_swap_path = swap;
      chmod_swap_target = sentinel;
      const ApiFsOperation op = chmod_one(f, "swap", "777");
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(chmod_refusals == 3 && path_mode(sentinel) == 0600);
      chmod_refuses_nofollow = false;
      chmod_swap_path = 0;
   }
   remove_all(base);
}

// Arguments that are wrong everywhere.
static void test_mutation_arguments()
{
   xstring base, root, outside, p;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(outside, base, "outside");
   make_dir(outside);
   {
      FsFixture f(root);
      ApiFsOperation out;
      const char *none[1] = { 0 };
      assert(f.fs.StartMkdir(f.sid, paths_params(none, 0), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartMkdir(f.sid, paths_params(0, 1), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartMkdir(f.sid, paths_params(none, 1), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      const char *empty[1] = { "" };
      assert(f.fs.StartMkdir(f.sid, paths_params(empty, 1), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartMkdir("", paths_params(empty, 1), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      const char *one[1] = { "x" };
      assert(f.fs.StartMkdir("nope", paths_params(one, 1), &out).code == LFTP_API_ERR_NOT_FOUND);
      // 1000 operands are the most; a path is at most 4096 bytes
      RefArray<xstring> names;
      xarray<const char *> many;
      for(int i = 0; i < 1001; i++) {
         xstring *n = new xstring;
         n->setf("many%d", i);
         names.append(n);
         many.append(names[i]->get());
      }
      assert(f.fs.StartMkdir(f.sid, paths_params(many.get(), 1001), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      ApiFsOperation done;
      ApiStatus st = f.fs.StartMkdir(f.sid, paths_params(many.get(), 1000), &done);
      expect_done(finish_start(f.fs, st, done, LFTP_API_FS_MKDIR), 1000);
      xstring big;
      big.set("");
      for(int i = 0; i < 4097; i++)
         big.append('a');
      const char *bigp[1] = { big.get() };
      assert(f.fs.StartMkdir(f.sid, paths_params(bigp, 1), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      // URL forms and a path outside
      const char *url[1] = { "file:///tmp/x" };
      assert(f.fs.StartMkdir(f.sid, paths_params(url, 1), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      const char *out_dir[1] = { outside.get() };
      assert(f.fs.StartMkdir(f.sid, paths_params(out_dir, 1), &out).code == LFTP_API_ERR_POLICY_DENIED);
      const char *up[1] = { "../x" };
      assert(f.fs.StartMkdir(f.sid, paths_params(up, 1), &out).code == LFTP_API_ERR_POLICY_DENIED);
      join_path(p, outside, "x");
      assert(!path_exists(p));
      // a limit that is negative
      lftp_api_fs_paths_params_t pp = paths_params(one, 1);
      pp.limits.timeout_ms = -1;
      assert(f.fs.StartMkdir(f.sid, pp, &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      lftp_api_fs_mv_params_t mp = mv_params("x", "y");
      mp.timeout_ms = -1;
      assert(f.fs.StartMv(f.sid, mp, &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   remove_all(base);
}

// The small corrections to fs_check_mutation_target(), and the FTP-only comparison
// for servers whose VMS and Windows paths lftp shows in Unix form.
static void test_ftp_alias_and_path_corrections()
{
   // a "~bob" base is a Unix one: brackets and colons are ordinary there
   assert(fs_check_mutation_target("a[1].txt", "~bob", "~bob", "path").ok());
   assert(fs_check_mutation_target("a:b", "~bob", "~bob", "path").ok());
   assert(fs_check_mutation_target("a[1].txt", "/home/bob", "/home/bob", "path").ok());
   // a cwd of a form of its own still makes them unknown
   assert(fs_check_mutation_target("a[1].txt", "DISK$USER:[ALICE]", "", "path").code == LFTP_API_ERR_CONFLICT);
   assert(fs_check_mutation_target("a[1].txt", "~", "DISK$USER:[ALICE]", "path").code == LFTP_API_ERR_CONFLICT);
   // "~" and "~bob" themselves stay refused
   assert(fs_check_mutation_target("~", "~bob", "~bob", "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target("~bob", "~bob", "~bob", "path").code == LFTP_API_ERR_INVALID_ARGUMENT);

   // a target of 4096 bytes against a long cwd, and the parents of a long cwd
   xstring name(""), long_cwd(""), ancestor("");
   for(int i = 0; i < 4096; i++)
      name.append('n');
   assert(name.length() == 4096);
   assert(fs_check_mutation_target(name, "/", "", "path").ok());
   assert(fs_check_mutation_target(name, "", "", "path").ok());
   assert(fs_check_mutation_target(name, "~", "/home/a", "path").ok());
   long_cwd.set("/");
   for(int i = 0; i < 2000; i++)
      long_cwd.append('x');
   ancestor.set(long_cwd);
   long_cwd.append('/');
   for(int i = 0; i < 2000; i++)
      long_cwd.append('y');
   assert(fs_check_mutation_target(name, long_cwd, "/home/a", "path").ok());
   assert(fs_check_mutation_target(long_cwd, long_cwd, "/home/a", "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(fs_check_mutation_target(ancestor, long_cwd, "/home/a", "path").code == LFTP_API_ERR_INVALID_ARGUMENT);
   xstring below;
   below.setf("%s/sub", long_cwd.get());
   assert(fs_check_mutation_target(below, long_cwd, "/home/a", "path").ok());
   assert(fs_check_ftp_alias(name, long_cwd, "/home/a", "path").ok());

   // FTP: the same place in another case or with trailing dots
   static const struct { const char *path, *cwd, *home; lftp_api_err_t want; } cases[] = {
      { "/ALICE", "/alice", "/alice", LFTP_API_ERR_CONFLICT },
      { "/Alice/", "/pub", "/alice", LFTP_API_ERR_CONFLICT },
      { "/alice.", "/pub", "/alice", LFTP_API_ERR_CONFLICT },
      { "/PUB", "/pub/sub", "/alice", LFTP_API_ERR_CONFLICT },
      { "/PUB/Sub", "/pub/sub", "/alice", LFTP_API_ERR_CONFLICT },
      { "ALICE", "/", "/alice", LFTP_API_ERR_CONFLICT },
      { "~/..", "/x", "/alice/home", LFTP_API_ERR_INVALID_ARGUMENT },
      { "/ALICE/x", "/alice", "/alice", LFTP_API_OK },
      { "/alice/x", "/srv", "/alice", LFTP_API_OK },
      { "/other", "/srv", "/alice", LFTP_API_OK },
      { "x", "/srv", "/alice", LFTP_API_OK },
      { "a:b", "/srv", "/alice", LFTP_API_OK },
      { "/ALICE", "/srv", "", LFTP_API_OK },
      { "[ALICE]", "/srv", "/alice", LFTP_API_ERR_CONFLICT },
      { "[ALICE]x", "~", "", LFTP_API_ERR_CONFLICT },
      { "DISK$USER:[ALICE]", "/srv", "/alice", LFTP_API_ERR_CONFLICT },
      { "dua0:[alice.sub]", "/srv", "/alice", LFTP_API_ERR_CONFLICT },
      { "...", "/srv", "/alice", LFTP_API_ERR_CONFLICT },
   };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      ApiStatus st = fs_check_mutation_target(cases[i].path, cases[i].cwd, cases[i].home, "path");
      if(st.ok())
         st = fs_check_ftp_alias(cases[i].path, cases[i].cwd, cases[i].home, "path");
      if(st.code != cases[i].want)
         (void)fprintf(stderr, "ftp alias '%s' cwd '%s' home '%s': code %d, want %d\n", cases[i].path, cases[i].cwd,
                       cases[i].home, static_cast<int>(st.code), static_cast<int>(cases[i].want));
      assert(st.code == cases[i].want);
   }
}

// A backend that does what it is told when it is told to be ready, to see what the
// operation does between a change that has been sent and the timeout.
class SlowMutationBackend : public FsBackend {
public:
   int started;
   bool ready;
   SlowMutationBackend() : started(0), ready(false) {}
   bool IsLocal() const { return true; }
   ApiStatus Resolve(const char *, bool, xstring *) { return ApiStatus::Ok(); }
   ApiStatus StartList(const char *, bool, bool, unsigned) { return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no"); }
   ApiStatus StartRead(const char *, long long) { return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no"); }
   ApiStatus StartMutation(const FsMutation &)
   {
      started++;
      return ApiStatus::Ok();
   }
   fs_poll_t Poll(ApiStatus *) { return ready ? FS_READY : FS_PENDING; }
   FileSet *TakeList(bool *) { return 0; }
   int Read(char *, int, bool *) { return -1; }
   void Abort() {}
   void GetLocation(xstring_c *cwd, xstring_c *home) const
   {
      if(cwd)
         cwd->set("/");
      if(home)
         home->set("");
   }
};

// A change that has been confirmed is counted even when the timeout passes in the
// same step (the service settles before it looks at the clock).
static void test_mutation_settles_before_timeout()
{
   SlowMutationBackend *be = new SlowMutationBackend;
   lftp_api_fs_limits_t asked;
   memset(&asked, 0, sizeof(asked));
   asked.timeout_ms = 20;
   FsLimits lim;
   assert(fs_resolve_limits(asked, &lim).ok());
   long long ctx = 0;
   FsMutateOperation op(be, LFTP_API_FS_RM, "t1", "s1", lim, &ctx, 1LL << 30);
   FsMutation m;
   m.kind = FsMutation::REMOVE_FILE;
   m.path.set("/x/y");
   op.Append(m)->label.set("y");
   assert(op.Begin().ok());
   op.Tick();            // the change is sent and not confirmed yet
   assert(op.IsRunning() && be->started == 1 && op.Info().items_ok == 0);
   usleep(40000);        // past the deadline
   be->ready = true;     // ... and the confirmation arrives
   op.Settle();
   assert(op.Info().items_ok == 1);
   assert(op.CheckTimeout(fs_monotonic_ms()));
   assert(op.Info().state == LFTP_API_FS_FAILED && op.Info().error_code == LFTP_API_ERR_TIMEOUT);
   assert(op.Info().items_ok == 1);
}

// A remote file system that is told what one entry looks like, and that counts the
// changes it is asked for.
class ScriptedRemoteBackend : public FsBackend {
public:
   const char *proto;
   FileInfo::type type;
   bool typed;
   int *changes;   // the operation frees the backend when it ends: the count lives outside
   ScriptedRemoteBackend(const char *p, bool has_type, FileInfo::type t, int *count)
      : proto(p), type(t), typed(has_type), changes(count) {}
   bool IsLocal() const { return false; }
   const char *Protocol() const { return proto; }
   ApiStatus Resolve(const char *, bool, xstring *) { return ApiStatus::Ok(); }
   ApiStatus StartList(const char *, bool, bool, unsigned) { return ApiStatus::Ok(); }
   ApiStatus StartRead(const char *, long long) { return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no"); }
   ApiStatus StartMutation(const FsMutation &)
   {
      (*changes)++;
      return ApiStatus::Ok();
   }
   fs_poll_t Poll(ApiStatus *) { return FS_READY; }
   FileSet *TakeList(bool *was_directory)
   {
      if(was_directory)
         *was_directory = false;
      FileSet *set = new FileSet;
      FileInfo *fi = new FileInfo("x");
      if(typed)
         fi->SetType(type);
      set->Add(fi);
      return set;
   }
   int Read(char *, int, bool *) { return -1; }
   void Abort() {}
   void GetLocation(xstring_c *cwd, xstring_c *home) const
   {
      if(cwd)
         cwd->set("/pub");
      if(home)
         home->set("/");
   }
};

// rm sends a DELETE on HTTP only for what the server says is a plain file; a
// directory is refused by its own check, anything else (a link, a redirect, an
// entry of no known type) by this one.
static void test_http_rm_takes_plain_files_only()
{
   struct Case { bool typed; FileInfo::type type; bool deleted; };
   static const Case cases[] = {
      { true, FileInfo::NORMAL, true }, { true, FileInfo::DIRECTORY, false }, { true, FileInfo::SYMLINK, false },
      { true, FileInfo::REDIRECT, false }, { false, FileInfo::NORMAL, false },
   };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      int changes = 0;
      ScriptedRemoteBackend *be = new ScriptedRemoteBackend("http", cases[i].typed, cases[i].type, &changes);
      lftp_api_fs_limits_t asked;
      memset(&asked, 0, sizeof(asked));
      FsLimits lim;
      assert(fs_resolve_limits(asked, &lim).ok());
      long long ctx = 0;
      FsMutateOperation op(be, LFTP_API_FS_RM, "t1", "s1", lim, &ctx, 1LL << 30);
      FsMutation m;
      m.kind = FsMutation::REMOVE_FILE;
      m.path.set("/pub/x");
      op.Append(m)->label.set("x");
      assert(op.Begin().ok());
      for(int step = 0; step < 100 && op.IsRunning(); step++) {
         op.Settle();
         op.Tick();
      }
      assert(!op.IsRunning());
      if(changes != (cases[i].deleted ? 1 : 0))
         (void)fprintf(stderr, "case %d: %d changes, state %d, error %d\n", static_cast<int>(i), changes,
                       static_cast<int>(op.Info().state), static_cast<int>(op.Info().error_code));
      assert(changes == (cases[i].deleted ? 1 : 0));
      if(cases[i].deleted)
         assert(op.Info().state == LFTP_API_FS_DONE);
      else
         assert(op.Info().state == LFTP_API_FS_FAILED && op.Info().error_code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
}

// ---------------------------------------------------------------------------
// Recursive and pattern changes (rm -r, mrm, mmv, chmod -R)
// ---------------------------------------------------------------------------

// A path below `base`, kept in `out`.
static const char *at(xstring &out, const xstring &base, const char *rel)
{
   out.setf("%s/%s", base.get(), rel);
   return out.get();
}

static void mk_dir(const xstring &base, const char *rel)
{
   xstring p;
   at(p, base, rel);
   make_dir(p);
}

static void mk_file(const xstring &base, const char *rel, const char *text = "x")
{
   xstring p;
   at(p, base, rel);
   write_text(p, text);
}

static void mk_link(const xstring &base, const char *rel, const char *target)
{
   xstring p;
   at(p, base, rel);
   make_link(target, p);
}

// `count` files "<prefix>000".. in base/rel.
static void mk_many(const xstring &base, const char *rel, const char *prefix, int count)
{
   for(int i = 0; i < count; i++) {
      xstring p;
      p.setf("%s/%s/%s%03d", base.get(), rel, prefix, i);
      write_text(p, "m");
   }
}

static bool has(const xstring &base, const char *rel)
{
   xstring p;
   return path_exists(at(p, base, rel));
}

// Entries below `path` (not counted itself), links not followed.
static long count_below(const char *path)
{
   DIR *d = opendir(path);
   if(!d)
      return 0;
   long n = 0;
   struct dirent *e;
   while((e = readdir(d)) != 0) {
      if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
         continue;
      n++;
      xstring child;
      child.setf("%s/%s", path, e->d_name);
      if(path_is_dir(child))
         n += count_below(child);
   }
   closedir(d);
   return n;
}

static lftp_api_fs_rm_params_t scan_params(const char *const *paths, size_t n, bool patterns, bool recursive)
{
   lftp_api_fs_rm_params_t p = rm_params(paths, n);
   p.patterns = patterns ? 1 : 0;
   p.recursive = recursive ? 1 : 0;
   return p;
}

static lftp_api_fs_mmv_params_t mmv_params(const char *const *patterns, size_t n, const char *dest,
                                           bool overwrite = false)
{
   lftp_api_fs_mmv_params_t p;
   memset(&p, 0, sizeof(p));
   p.patterns = patterns;
   p.pattern_count = n;
   p.dest_dir = dest;
   p.overwrite = overwrite ? 1 : 0;
   return p;
}

static ApiFsOperation run_rm_p(FilesystemService &fs, const char *sid, const lftp_api_fs_rm_params_t &p)
{
   ApiFsOperation started;
   ApiStatus st = fs.StartRm(sid, p, &started);
   return finish_start(fs, st, started, LFTP_API_FS_RM);
}

// rm of one operand with the two flags.
static ApiFsOperation run_rm1(FilesystemService &fs, const char *sid, const char *path, bool patterns, bool recursive)
{
   const char *paths[1] = { path };
   return run_rm_p(fs, sid, scan_params(paths, 1, patterns, recursive));
}

static ApiFsOperation run_mmv1(FilesystemService &fs, const char *sid, const char *pattern, const char *dest,
                               bool overwrite = false)
{
   const char *patterns[1] = { pattern };
   ApiFsOperation started;
   ApiStatus st = fs.StartMmv(sid, mmv_params(patterns, 1, dest, overwrite), &started);
   return finish_start(fs, st, started, LFTP_API_FS_MMV);
}

static ApiFsOperation run_chmod_r(FilesystemService &fs, const char *sid, const char *path, const char *mode)
{
   const char *paths[1] = { path };
   lftp_api_fs_chmod_params_t p = chmod_params(paths, 1, mode);
   p.recursive = 1;
   ApiFsOperation started;
   ApiStatus st = fs.StartChmod(sid, p, &started);
   return finish_start(fs, st, started, LFTP_API_FS_CHMOD);
}

// The code of the item error for `path`; OK when there is none. It must be there once.
static lftp_api_err_t item_code(FilesystemService &fs, const ApiFsOperation &op, const char *path)
{
   xarray_p<ApiFsItemError> &errors = error_scratch();
   assert(fs.GetItemErrors(S(op.op_id), errors).ok());
   lftp_api_err_t code = LFTP_API_OK;
   int found = 0;
   for(int i = 0; i < errors.count(); i++) {
      if(!strcmp(S(errors[i]->path), path)) {
         code = errors[i]->code;
         found++;
      }
   }
   assert(found <= 1);
   return code;
}

static void show_errors(FilesystemService &fs, const ApiFsOperation &op)
{
   xarray_p<ApiFsItemError> &errors = error_scratch();
   assert(fs.GetItemErrors(S(op.op_id), errors).ok());
   for(int i = 0; i < errors.count(); i++)
      (void)fprintf(stderr, "  item %s: %d %s\n", S(errors[i]->path), static_cast<int>(errors[i]->code),
                    S(errors[i]->message));
}

// Steps until something has been changed; the operation is still running then.
static ApiFsOperation step_until_changing(FilesystemService &fs, const char *op_id)
{
   ApiFsOperation op;
   for(int i = 0; i < 10000; i++) {
      assert(fs.GetOperation(op_id, &op).ok());
      if(op.state != LFTP_API_FS_RUNNING || op.items_ok > 0)
         break;
      fs_step(fs);
   }
   assert(op.state == LFTP_API_FS_RUNNING && op.items_ok > 0);
   return op;
}

static void test_recursive_rm()
{
   xstring base, root, outside, p;
   make_base(base);
   at(root, base, "root");
   make_dir(root);
   at(outside, base, "outside");
   make_dir(outside);
   mk_file(outside, "sentinel", "out");
   mk_dir(root, "keepdir");
   mk_file(root, "keepdir/k");
   mk_file(root, "keepfile");
   mk_dir(root, "tree");
   mk_file(root, "tree/a");
   mk_file(root, "tree/b");
   mk_file(root, "tree/.hidden");
   mk_dir(root, "tree/sub");
   mk_file(root, "tree/sub/c");
   mk_dir(root, "tree/sub/deeper");
   mk_file(root, "tree/sub/deeper/d");
   mk_dir(root, "tree/empty");
   mk_link(root, "tree/l_in", "../keepdir");
   mk_link(root, "tree/l_out", outside);
   mk_link(root, "tree/l_file", "../keepfile");
   assert(mkfifo(at(p, root, "tree/fifo"), 0600) == 0);
   mk_link(root, "dl", "keepdir");
   {
      FsFixture f(root);
      const int fds = count_open_descriptors();
      // without recursive a directory stays, also as a literal operand of mrm
      ApiFsOperation op = run_rm1(f.fs, f.sid, "tree", true, false);
      expect_failed(op, LFTP_API_ERR_INVALID_ARGUMENT, 0, 1);
      assert(has(root, "tree/a") && has(root, "tree/sub/deeper/d"));
      // the tree goes, children first; links are removed and their targets kept
      op = run_rm1(f.fs, f.sid, "tree", false, true);
      expect_done(op, 13);
      assert(!has(root, "tree"));
      assert(has(root, "keepdir/k") && has(root, "keepfile") && has(outside, "sentinel"));
      // a link to a directory as the operand: the link, never what it holds
      expect_done(run_rm1(f.fs, f.sid, "dl", false, true), 1);
      assert(!has(root, "dl") && has(root, "keepdir/k"));
      mk_link(root, "dl", "keepdir");
      expect_done(run_rm1(f.fs, f.sid, "dl/", false, true), 1);
      assert(!has(root, "dl") && has(root, "keepdir/k"));
      // one operand that cannot be scanned: nothing is changed
      const char *two[2] = { "keepdir", "missing" };
      op = run_rm_p(f.fs, f.sid, scan_params(two, 2, false, true));
      expect_failed(op, LFTP_API_ERR_NOT_FOUND, 0, 0);
      assert(has(root, "keepdir/k"));
      // a file is no tree
      expect_done(run_rm1(f.fs, f.sid, "keepfile", false, true), 1);
      assert(!has(root, "keepfile"));
      // targets that are refused, before anything starts
      const char *refused[] = { ".", "./", "/", "~", "..", "keepdir/..", root.get(), base.get() };
      for(size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
         const char *one[1] = { refused[i] };
         ApiFsOperation out;
         ApiStatus st = f.fs.StartRm(f.sid, scan_params(one, 1, false, true), &out);
         assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
         st = f.fs.StartRm(f.sid, scan_params(one, 1, true, true), &out);
         assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      }
      assert(has(root, "keepdir/k"));
      assert(count_open_descriptors() == fds);
   }
   remove_all(base);
}

// 600 files and then a directory that is swapped for a link once the first files are gone.
static void rm_swap_case(bool target_outside)
{
   xstring base, root, outside, other, z, z_moved;
   make_base(base);
   at(root, base, "root");
   make_dir(root);
   at(outside, base, "outside");
   make_dir(outside);
   mk_dir(root, "other");
   at(other, root, "other");
   const xstring &target = target_outside ? outside : other;
   mk_file(target, "victim", "s");
   mk_file(target, "v2", "s");
   mk_dir(root, "tree");
   mk_many(root, "tree", "a", 600);
   mk_dir(root, "tree/zz");
   mk_file(root, "tree/zz/victim");
   mk_file(root, "tree/zz/v2");
   at(z, root, "tree/zz");
   at(z_moved, base, "zz.real");
   {
      FsFixture f(root);
      const char *one[1] = { "tree" };
      ApiFsOperation op;
      assert(f.fs.StartRm(f.sid, scan_params(one, 1, false, true), &op).ok());
      xstring id;
      id.set(S(op.op_id));
      op = step_until_changing(f.fs, id);
      assert(op.items_ok <= 64);
      rename_to(z, z_moved);
      make_link(target, z);
      op = wait_op(f.fs, id);
      if(op.items_failed != 4)
         show_errors(f.fs, op);
      expect_failed(op, LFTP_API_ERR_POLICY_DENIED, 600, 4);
      assert(item_code(f.fs, op, "tree/zz/victim") == LFTP_API_ERR_POLICY_DENIED);
      assert(item_code(f.fs, op, "tree/zz/v2") == LFTP_API_ERR_POLICY_DENIED);
      assert(item_code(f.fs, op, "tree/zz") == LFTP_API_ERR_CONFLICT);
      assert(item_code(f.fs, op, "tree") == LFTP_API_ERR_CONFLICT);
   }
   assert(has(target, "victim") && has(target, "v2"));
   assert(path_is_link(z) && has(base, "zz.real/victim"));
   remove_all(base);
}

// A forked process swaps a directory of the tree for a link as fast as it can.
static void rm_swapper_main(const char *d, const char *d_real, const char *target, pid_t parent)
{
   struct timespec t0;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   for(;;) {
      if(seconds_since(t0) > 3.0 || getppid() != parent)
         _exit(0);
      // the tree is removed and made again meanwhile: a failed call is no error
      if(rename(d, d_real) == 0) {
         if(symlink(target, d) == 0) {
            (void)usleep(50);
            (void)unlink(d);
         }
         (void)rename(d_real, d);
         (void)usleep(50);
      }
   }
}

static void rm_swap_race(bool target_outside)
{
   xstring base, root, outside, other, d, d_real;
   make_base(base);
   at(root, base, "root");
   make_dir(root);
   at(outside, base, "outside");
   make_dir(outside);
   mk_dir(root, "other");
   at(other, root, "other");
   const xstring &target = target_outside ? outside : other;
   mk_many(target, ".", "v", 20);
   at(d, root, "tree/d");
   at(d_real, root, "d.real");
   mk_dir(root, "tree");
   {
      FsFixture f(root);
      void (*old_abort)(int) = signal(SIGABRT, kill_swapper_on_abort);
      const pid_t parent = getpid();
      pid_t pid = fork();
      assert(pid >= 0);
      if(pid == 0)
         rm_swapper_main(d, d_real, target, parent);
      swapper_pid = pid;
      long runs = 0, done = 0, failed = 0;
      struct timespec t0;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      while(seconds_since(t0) < 2.0) {
         (void)mkdir(at(d_real, root, "tree"), 0700);
         (void)mkdir(d, 0700);
         for(int i = 0; i < 20; i++) {
            xstring p;
            p.setf("%s/v%03d", d.get(), i);
            int fd = open(p, O_CREAT | O_WRONLY, 0600);
            if(fd >= 0)
               (void)close(fd);
         }
         at(d_real, root, "d.real");
         const char *one[1] = { "tree" };
         ApiFsOperation op;
         ApiStatus st = f.fs.StartRm(f.sid, scan_params(one, 1, false, true), &op);
         if(!st.ok())
            continue;
         xstring id;
         id.set(S(op.op_id));
         op = wait_op(f.fs, id);
         assert(op.state != LFTP_API_FS_RUNNING);
         runs++;
         if(op.state == LFTP_API_FS_DONE)
            done++;
         else
            failed++;
         assert(f.fs.ReleaseOperation(id).ok());
         // nothing behind the link has been touched
         for(int i = 0; i < 20; i++) {
            xstring p;
            p.setf("%s/v%03d", target.get(), i);
            assert(path_exists(p));
         }
      }
      kill(pid, SIGKILL);
      int status = 0;
      pid_t waited = waitpid(pid, &status, 0);
      swapper_pid = -1;
      (void)signal(SIGABRT, old_abort);
      (void)fprintf(stderr, "rm swap race: runs=%ld done=%ld failed=%ld\n", runs, done, failed);
      assert(waited == pid);
      assert(runs > 0);
   }
   remove_all(base);
}

static void test_recursive_rm_swap()
{
   rm_swap_case(true);
   rm_swap_case(false);
   rm_swap_race(true);
   rm_swap_race(false);
}

static void test_nothing_changes_before_the_scan_ends()
{
   xstring base, root;
   make_base(base);
   at(root, base, "root");
   make_dir(root);
   mk_dir(root, "big");
   mk_many(root, "big", "f", 20);
   mk_dir(root, "deep");
   mk_dir(root, "deep/sub");
   mk_file(root, "deep/sub/file");
   mk_file(root, "a1");
   mk_file(root, "a2");
   mk_dir(root, "t1");
   mk_many(root, "t1", "x", 6);
   mk_dir(root, "t2");
   mk_many(root, "t2", "y", 6);
   const long all = count_below(root);
   {
      FsFixture f(root);
      const char *big[1] = { "big" };
      lftp_api_fs_rm_params_t p = scan_params(big, 1, false, true);
      p.limits.max_entries = 10;
      ApiFsOperation op = run_rm_p(f.fs, f.sid, p);
      expect_failed(op, LFTP_API_ERR_PAYLOAD_TOO_LARGE, 0, 0);
      assert(count_below(root) == all);
      p.limits.max_entries = 0;
      p.limits.max_result_bytes = 2000;
      expect_failed(run_rm_p(f.fs, f.sid, p), LFTP_API_ERR_PAYLOAD_TOO_LARGE, 0, 0);
      assert(count_below(root) == all);
      const char *deep[1] = { "deep" };
      lftp_api_fs_rm_params_t dp = scan_params(deep, 1, false, true);
      dp.limits.depth_cap = 1;
      expect_failed(run_rm_p(f.fs, f.sid, dp), LFTP_API_ERR_PAYLOAD_TOO_LARGE, 0, 0);
      assert(count_below(root) == all);
      const char *nomatch[2] = { "a*", "nomatch*" };
      expect_failed(run_rm_p(f.fs, f.sid, scan_params(nomatch, 2, true, false)), LFTP_API_ERR_NOT_FOUND, 0, 0);
      assert(count_below(root) == all);
      // the limits hold for the whole operation, not for each walk
      const char *two[2] = { "t1", "t2" };
      lftp_api_fs_rm_params_t tp = scan_params(two, 2, false, true);
      tp.limits.max_entries = 10;
      expect_failed(run_rm_p(f.fs, f.sid, tp), LFTP_API_ERR_PAYLOAD_TOO_LARGE, 0, 0);
      assert(count_below(root) == all);
      const char *two_p[2] = { "t1/*", "t2/*" };
      lftp_api_fs_rm_params_t pp = scan_params(two_p, 2, true, false);
      pp.limits.max_entries = 10;
      expect_failed(run_rm_p(f.fs, f.sid, pp), LFTP_API_ERR_PAYLOAD_TOO_LARGE, 0, 0);
      assert(count_below(root) == all);
      // chmod -R: the same
      assert(chmod(under(root, "big"), 0755) == 0);
      const char *cm[1] = { "big" };
      lftp_api_fs_chmod_params_t cp = chmod_params(cm, 1, "700");
      cp.recursive = 1;
      cp.limits.max_entries = 10;
      ApiFsOperation started;
      ApiStatus st = f.fs.StartChmod(f.sid, cp, &started);
      expect_failed(finish_start(f.fs, st, started, LFTP_API_FS_CHMOD), LFTP_API_ERR_PAYLOAD_TOO_LARGE, 0, 0);
      assert(path_mode(under(root, "big")) == 0755 && path_mode(under(root, "big/f000")) == 0600);
      // mmv: a pattern without a match moves nothing
      const char *mv[2] = { "a*", "nomatch*" };
      st = f.fs.StartMmv(f.sid, mmv_params(mv, 2, "big"), &started);
      expect_failed(finish_start(f.fs, st, started, LFTP_API_FS_MMV), LFTP_API_ERR_NOT_FOUND, 0, 0);
      assert(has(root, "a1") && has(root, "a2") && count_below(root) == all);
      // and with room for all of them the two trees go
      tp.limits.max_entries = 14;
      expect_done(run_rm_p(f.fs, f.sid, tp), 14);
      assert(!has(root, "t1") && !has(root, "t2"));
   }
   remove_all(base);
}

// vanish: the file is gone by its turn, so its directory is empty and would be removed
// were it not for the failure; else it is a directory by then.
static void failed_child_case(bool vanish)
{
   xstring base, root, x;
   make_base(base);
   at(root, base, "root");
   make_dir(root);
   mk_dir(root, "tree");
   mk_many(root, "tree", "f", 100);
   mk_file(root, "tree/k1");
   mk_dir(root, "tree/sub");
   mk_file(root, "tree/sub/s1");
   mk_dir(root, "tree/sub/inner");
   mk_file(root, "tree/sub/inner/x");
   mk_dir(root, "tree/other");
   mk_file(root, "tree/other/o1");
   mk_file(root, "tree/z1");
   {
      FsFixture f(root);
      const char *one[1] = { "tree" };
      ApiFsOperation op;
      assert(f.fs.StartRm(f.sid, scan_params(one, 1, false, true), &op).ok());
      xstring id;
      id.set(S(op.op_id));
      op = step_until_changing(f.fs, id);
      at(x, root, "tree/sub/inner/x");
      remove_name(x);
      if(!vanish)
         make_dir(x);
      const lftp_api_err_t why = vanish ? LFTP_API_ERR_NOT_FOUND : LFTP_API_ERR_INVALID_ARGUMENT;
      op = wait_op(f.fs, id);
      if(op.items_failed != 4)
         show_errors(f.fs, op);
      expect_failed(op, why, 105, 4);
      assert(item_code(f.fs, op, "tree/sub/inner/x") == why);
      assert(item_code(f.fs, op, "tree/sub/inner") == LFTP_API_ERR_CONFLICT);
      assert(item_code(f.fs, op, "tree/sub") == LFTP_API_ERR_CONFLICT);
      assert(item_code(f.fs, op, "tree") == LFTP_API_ERR_CONFLICT);
      // every sibling is gone; sub, sub/inner (and x, when it is a directory) stay
      assert(count_below(under(root, "tree")) == (vanish ? 2 : 3));
   }
   remove_all(base);
}

static void test_failed_child_protects_parent()
{
   failed_child_case(false);
   failed_child_case(true);
}

static void test_mrm_matches()
{
   xstring base, root, sdir, p, abs;
   make_base(base);
   at(root, base, "root");
   make_dir(root);
   mk_dir(root, "s");
   mk_file(root, "s/.hid");
   mk_file(root, "s/v1");
   mk_dir(root, "s/d");
   mk_file(root, "s/d/inside");
   mk_dir(root, "d1");
   mk_file(root, "d1/f1");
   mk_file(root, "d1/f2");
   mk_dir(root, "d2");
   mk_file(root, "d2/f1");
   mk_file(root, "d2/g");
   // the link's target lies one level deeper, where "*/f?" does not reach
   mk_dir(root, "far");
   mk_dir(root, "far/keep");
   mk_file(root, "far/keep/f1");
   mk_link(root, "dl", "far/keep");
   mk_file(root, "q*");
   mk_file(root, "qq");
   mk_file(root, "v1");
   mk_file(root, "v2");
   at(sdir, root, "s");
   {
      FsFixture f(root);
      xstring sid;
      f.OpenFileSession(sdir, sid);
      // "*" skips a leading dot; a directory match stays, the others go
      ApiFsOperation op = run_rm1(f.fs, sid, "*", true, false);
      expect_failed(op, LFTP_API_ERR_INVALID_ARGUMENT, 1, 1);
      assert(item_code(f.fs, op, "d") == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(!has(root, "s/v1") && has(root, "s/.hid") && has(root, "s/d/inside"));
      expect_done(run_rm1(f.fs, sid, ".h*", true, false), 1);
      assert(!has(root, "s/.hid"));
      // a directory on the way is entered, a link is not
      expect_done(run_rm1(f.fs, f.sid, "*/f?", true, false), 3);
      assert(!has(root, "d1/f1") && !has(root, "d1/f2") && !has(root, "d2/f1"));
      assert(has(root, "far/keep/f1") && has(root, "d2/g"));
      // a quoted wildcard is a plain name
      expect_done(run_rm1(f.fs, f.sid, "q\\*", true, false), 1);
      assert(!has(root, "q*") && has(root, "qq"));
      // the same file through two patterns is removed once
      const char *twice[3] = { "v1", "v*", "./v?" };
      expect_done(run_rm_p(f.fs, f.sid, scan_params(twice, 3, true, false)), 2);
      assert(!has(root, "v1") && !has(root, "v2"));
      // a match that is the working directory or a parent of it: nothing changes
      mk_file(root, "zz");
      xstring pattern;
      pattern.setf("%s/*", root.get());
      const char *cwdp[1] = { pattern.get() };
      ApiFsOperation out;
      ApiStatus st = f.fs.StartRm(sid, scan_params(cwdp, 1, true, true), &out);
      assert(st.ok());
      op = wait_op(f.fs, S(out.op_id));
      expect_failed(op, LFTP_API_ERR_INVALID_ARGUMENT, 0, 0);
      assert(has(root, "zz") && has(root, "s/d/inside") && has(root, "d2/g"));
      // refused at once: "..", "~user" and URLs
      const char *bad[] = { "../*", "a*/../x", "~root/*", "~r*", "file:*", "d1/\\.\\./x*" };
      for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
         const char *one[1] = { bad[i] };
         st = f.fs.StartRm(f.sid, scan_params(one, 1, true, false), &out);
         if(st.code != LFTP_API_ERR_INVALID_ARGUMENT)
            (void)fprintf(stderr, "pattern %s: %d\n", bad[i], static_cast<int>(st.code));
         assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      }
      // "d*/" takes directories only, never a link
      op = run_rm1(f.fs, f.sid, "d*/", true, true);
      expect_done(op, 3);
      assert(!has(root, "d1") && !has(root, "d2") && has(root, "dl") && has(root, "far/keep/f1"));
      // a link among the matches goes, what it points at stays
      expect_done(run_rm1(f.fs, f.sid, "d*", true, true), 1);
      assert(!has(root, "dl") && has(root, "far/keep/f1"));
   }
   remove_all(base);
}

static void mmv_tree(const xstring &root)
{
   mk_dir(root, "src");
   mk_file(root, "src/a.txt", "src-a");
   mk_file(root, "src/b.txt", "src-b");
   mk_file(root, "src/c.txt", "src-c");
   mk_dir(root, "src/dir");
   mk_file(root, "src/dir/inside");
   mk_dir(root, "other");
   mk_file(root, "other/a.txt", "other-a");
   mk_dir(root, "dest");
   mk_file(root, "dest/b.txt", "dest-b");
}

static bool content_is(const xstring &base, const char *rel, const char *want)
{
   xstring p, text;
   read_all(at(p, base, rel), text);
   return !strcmp(text, want);
}

static void test_mmv()
{
   for(int overwrite = 0; overwrite < 2; overwrite++) {
      xstring base, root;
      make_base(base);
      at(root, base, "root");
      make_dir(root);
      mmv_tree(root);
      mk_file(root, "file");
      {
         FsFixture f(root);
         // the destination has to be a directory, or nothing moves
         expect_failed(run_mmv1(f.fs, f.sid, "src/*", "nodest"), LFTP_API_ERR_NOT_FOUND, 0, 0);
         expect_failed(run_mmv1(f.fs, f.sid, "src/*", "file"), LFTP_API_ERR_INVALID_ARGUMENT, 0, 0);
         assert(has(root, "src/a.txt") && has(root, "src/c.txt"));
         const char *two[2] = { "src/*", "other/a.txt" };
         ApiFsOperation started;
         ApiStatus st = f.fs.StartMmv(f.sid, mmv_params(two, 2, "dest", overwrite != 0), &started);
         ApiFsOperation op = finish_start(f.fs, st, started, LFTP_API_FS_MMV);
         // b.txt is there already; the second a.txt is taken, with or without overwrite
         if(overwrite) {
            expect_failed(op, LFTP_API_ERR_CONFLICT, 4, 1);
            assert(content_is(root, "dest/b.txt", "src-b") && !has(root, "src/b.txt"));
         } else {
            expect_failed(op, LFTP_API_ERR_CONFLICT, 3, 2);
            assert(content_is(root, "dest/b.txt", "dest-b") && content_is(root, "src/b.txt", "src-b"));
            assert(item_code(f.fs, op, "src/b.txt") == LFTP_API_ERR_CONFLICT);
         }
         assert(item_code(f.fs, op, "other/a.txt") == LFTP_API_ERR_CONFLICT);
         assert(content_is(root, "dest/a.txt", "src-a") && content_is(root, "other/a.txt", "other-a"));
         assert(content_is(root, "dest/c.txt", "src-c") && has(root, "dest/dir/inside") && !has(root, "src/dir"));
      }
      remove_all(base);
   }
   xstring base, root, abs;
   make_base(base);
   at(root, base, "root");
   make_dir(root);
   mk_dir(root, "m");
   mk_dir(root, "m/n");
   mk_file(root, "m/n/x");
   mk_dir(root, "dest");
   mk_file(root, "dest/a", "dest-a");
   mk_dir(root, "dest/dd");
   mk_link(root, "dest/l", "a");
   mk_dir(root, "src");
   mk_file(root, "src/l", "src-l");
   mk_file(root, "src/dd", "src-dd");
   mk_file(root, "src/ok", "src-ok");
   {
      FsFixture f(root);
      // a source that is its own target
      expect_failed(run_mmv1(f.fs, f.sid, "dest/a", "dest", true), LFTP_API_ERR_CONFLICT, 0, 1);
      assert(content_is(root, "dest/a", "dest-a"));
      // a match that is the destination, or a parent of it
      expect_failed(run_mmv1(f.fs, f.sid, "m*", "m/n"), LFTP_API_ERR_INVALID_ARGUMENT, 0, 1);
      expect_failed(run_mmv1(f.fs, f.sid, "m/n", "m/n"), LFTP_API_ERR_INVALID_ARGUMENT, 0, 1);
      assert(has(root, "m/n/x"));
      // overwrite never replaces a link or a directory
      ApiFsOperation op = run_mmv1(f.fs, f.sid, "src/*", "dest", true);
      expect_failed(op, LFTP_API_ERR_CONFLICT, 1, 2);
      assert(path_is_link(under(root, "dest/l")) && path_is_dir(under(root, "dest/dd")));
      assert(content_is(root, "src/l", "src-l") && content_is(root, "src/dd", "src-dd"));
      assert(content_is(root, "dest/ok", "src-ok"));
      // the working directory is not moved
      xstring sub_sid, sdir, pattern;
      at(sdir, root, "src");
      f.OpenFileSession(sdir, sub_sid);
      pattern.setf("%s/s*", root.get());
      const char *cwdp[1] = { pattern.get() };
      ApiFsOperation out;
      xstring dest;
      at(dest, root, "dest");
      assert(f.fs.StartMmv(sub_sid, mmv_params(cwdp, 1, dest), &out).ok());
      expect_failed(wait_op(f.fs, S(out.op_id)), LFTP_API_ERR_INVALID_ARGUMENT, 0, 0);
      assert(has(root, "src/l"));
      // arguments
      const char *one[1] = { "src/*" };
      assert(f.fs.StartMmv(f.sid, mmv_params(one, 1, ""), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartMmv(f.sid, mmv_params(one, 1, 0), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartMmv(f.sid, mmv_params(one, 0, "dest"), &out).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.StartMmv(f.sid, mmv_params(one, 1, "../x"), &out).code == LFTP_API_ERR_POLICY_DENIED);
      assert(f.fs.StartMmv(f.sid, mmv_params(one, 1, base), &out).code == LFTP_API_ERR_POLICY_DENIED);
   }
   remove_all(base);
}

static void test_recursive_chmod()
{
   xstring base, root, outside;
   make_base(base);
   at(root, base, "root");
   make_dir(root);
   at(outside, base, "outside");
   write_text(outside, "o");
   mk_dir(root, "tree");
   mk_file(root, "tree/f");
   mk_dir(root, "tree/sub");
   mk_file(root, "tree/sub/g");
   mk_link(root, "tree/l", "f");
   mk_link(root, "tree/lo", outside);
   mk_link(root, "tl", "tree");
   mk_dir(root, "many");
   mk_many(root, "many", "f", 100);
   assert(chmod(under(root, "tree"), 0700) == 0);
   assert(chmod(under(root, "tree/sub"), 0700) == 0);
   assert(chmod(under(root, "many"), 0700) == 0);
   assert(chmod(outside, 0600) == 0);
   {
      FsFixture f(root);
      // links are skipped and counted nowhere
      expect_done(run_chmod_r(f.fs, f.sid, "tree", "go+r"), 4);
      assert(path_mode(under(root, "tree")) == 0744 && path_mode(under(root, "tree/f")) == 0644);
      assert(path_mode(under(root, "tree/sub")) == 0744 && path_mode(under(root, "tree/sub/g")) == 0644);
      assert(path_mode(outside) == 0600);
      // "X" adds search to directories, not to files without it
      expect_done(run_chmod_r(f.fs, f.sid, "tree", "a+X"), 4);
      assert(path_mode(under(root, "tree/sub")) == 0755 && path_mode(under(root, "tree/sub/g")) == 0644);
      // an absolute mode
      expect_done(run_chmod_r(f.fs, f.sid, "tree", "700"), 4);
      assert(path_mode(under(root, "tree")) == 0700 && path_mode(under(root, "tree/sub/g")) == 0700);
      // a link as the operand, as without recursive
      expect_failed(run_chmod_r(f.fs, f.sid, "tl", "755"), LFTP_API_ERR_INVALID_ARGUMENT, 0, 1);
      assert(path_mode(under(root, "tree")) == 0700);
      // the special bits are refused at once
      const char *one[1] = { "tree" };
      lftp_api_fs_chmod_params_t cp = chmod_params(one, 1, "u+s");
      cp.recursive = 1;
      ApiFsOperation out;
      assert(f.fs.StartChmod(f.sid, cp, &out).code == LFTP_API_ERR_POLICY_DENIED);
      // children first: the directory changes after what it holds
      const char *many[1] = { "many" };
      lftp_api_fs_chmod_params_t mp = chmod_params(many, 1, "755");
      mp.recursive = 1;
      assert(f.fs.StartChmod(f.sid, mp, &out).ok());
      xstring id;
      id.set(S(out.op_id));
      ApiFsOperation op = step_until_changing(f.fs, id);
      assert(path_mode(under(root, "many/f000")) == 0755 && path_mode(under(root, "many")) == 0700);
      // a child that fails keeps the mode of its parents
      xstring last;
      at(last, root, "many/f099");
      remove_name(last);
      make_link(outside, last);
      op = wait_op(f.fs, id);
      expect_failed(op, LFTP_API_ERR_INVALID_ARGUMENT, 99, 2);
      assert(item_code(f.fs, op, "many") == LFTP_API_ERR_CONFLICT);
      assert(path_mode(under(root, "many")) == 0700 && path_mode(outside) == 0600);
   }
   remove_all(base);
}

static void test_recursive_cancel()
{
   for(int how = 0; how < 3; how++) {
      xstring base, root;
      make_base(base);
      at(root, base, "root");
      make_dir(root);
      mk_dir(root, "tree");
      mk_many(root, "tree", "f", 300);
      {
         FsFixture *f = new FsFixture(root);
         const int fds = count_open_descriptors();
         const char *one[1] = { "tree" };
         ApiFsOperation op;
         assert(f->fs.StartRm(f->sid, scan_params(one, 1, false, true), &op).ok());
         xstring id;
         id.set(S(op.op_id));
         if(how == 2) {
            // while it is still scanning
            fs_step(f->fs);
            assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING && op.items_ok == 0);
         } else {
            op = step_until_changing(f->fs, id);
         }
         if(how == 1) {
            delete f;   // the context goes while the operation runs
            SMTask::CollectGarbage();
            assert(count_below(under(root, "tree")) > 0);
            remove_all(base);
            continue;
         }
         assert(f->fs.CancelOperation(id).ok());
         assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
         const long gone = 300 - count_below(under(root, "tree"));
         assert(op.items_ok == gone && (how == 2 ? gone == 0 : gone > 0 && gone < 300));
         assert(f->fs.ResultBytesInUse() == 0);
         for(int i = 0; i < 10; i++)
            fs_step(f->fs);
         assert(300 - count_below(under(root, "tree")) == gone);
         assert(f->fs.ReleaseOperation(id).ok());
         assert(count_open_descriptors() == fds);
         delete f;
      }
      remove_all(base);
   }
}

// The same entry through two operands is handled once, and a failure below it keeps the
// directories of both.
static void test_duplicate_operands()
{
   // three operand orders, each with x turned into a directory and with x gone
   for(int i = 0; i < 6; i++) {
      const int order = i % 3;
      const bool vanish = i >= 3;
      xstring base, root, abs, x;
      make_base(base);
      at(root, base, "root");
      make_dir(root);
      mk_dir(root, "a");
      mk_dir(root, "a/b");
      mk_many(root, "a/b", "f", 100);
      mk_file(root, "a/b/x");
      mk_file(root, "a/k");
      at(abs, root, "a/b");
      {
         FsFixture f(root);
         const char *first[2] = { "a", "a/b" };
         const char *second[2] = { "a/b", "a" };
         const char *third[3] = { abs.get(), "./a", "a/b" };
         const char *const *paths = order == 0 ? first : order == 1 ? second : third;
         ApiFsOperation op;
         assert(f.fs.StartRm(f.sid, scan_params(paths, order == 2 ? 3 : 2, false, true), &op).ok());
         xstring id;
         id.set(S(op.op_id));
         op = step_until_changing(f.fs, id);
         at(x, root, "a/b/x");
         remove_name(x);
         if(!vanish)
            make_dir(x);
         op = wait_op(f.fs, id);
         if(op.items_failed != 3 || op.items_ok != 101)
            show_errors(f.fs, op);
         expect_failed(op, vanish ? LFTP_API_ERR_NOT_FOUND : LFTP_API_ERR_INVALID_ARGUMENT, 101, 3);
         assert(!has(root, "a/k") && count_below(under(root, "a")) == (vanish ? 1 : 2));
         assert(count_below(under(root, "a/b")) == (vanish ? 0 : 1));
      }
      remove_all(base);
   }
}

// FTP servers that show VMS paths in Unix form: the leaf is what is sent.
static void test_ftp_alias_leaf()
{
   static const char *const vms[] = { "./[ALICE]", "dir/[ALICE]", "dir/DISK:[X]", "a/b/[x]/", "[ALICE]" };
   for(size_t i = 0; i < sizeof(vms) / sizeof(vms[0]); i++) {
      ApiStatus st = fs_check_ftp_alias(vms[i], "/home/bob", "/home/bob", "path");
      if(st.code != LFTP_API_ERR_CONFLICT)
         (void)fprintf(stderr, "%s: %d\n", vms[i], static_cast<int>(st.code));
      assert(st.code == LFTP_API_ERR_CONFLICT);
   }
   assert(fs_check_ftp_alias("dir/a[1]", "/home/bob", "/home/bob", "path").ok());
   assert(fs_check_ftp_alias("dir/x:y", "/home/bob", "/home/bob", "path").ok());
}

// mkdir -p one component at a time (FISH, HTTP), with a server that confirms when told to.
class StepwiseMkdirBackend : public FsBackend {
public:
   int *started;
   bool *confirm;
   bool itself;
   bool mutating;
   StepwiseMkdirBackend(int *s, bool *c) : started(s), confirm(c), itself(false), mutating(false) {}
   bool IsLocal() const { return false; }
   const char *Protocol() const { return "fish"; }
   ApiStatus Resolve(const char *, bool, xstring *) { return ApiStatus::Ok(); }
   ApiStatus StartList(const char *, bool only_itself, bool, unsigned)
   {
      itself = only_itself;
      mutating = false;
      return ApiStatus::Ok();
   }
   ApiStatus StartRead(const char *, long long) { return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no"); }
   ApiStatus StartMutation(const FsMutation &)
   {
      (*started)++;
      mutating = true;
      return ApiStatus::Ok();
   }
   fs_poll_t Poll(ApiStatus *error)
   {
      if(mutating)
         return *confirm ? FS_READY : FS_PENDING;
      if(itself) {
         *error = ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such file");
         return FS_FAILED;
      }
      return FS_READY;
   }
   FileSet *TakeList(bool *was_directory)
   {
      if(was_directory)
         *was_directory = true;
      FileSet *set = new FileSet;
      set->Add(new FileInfo("."));
      return set;
   }
   int Read(char *, int, bool *) { return -1; }
   void Abort() {}
   void GetLocation(xstring_c *cwd, xstring_c *home) const
   {
      if(cwd)
         cwd->set("/pub");
      if(home)
         home->set("/");
   }
};

static void test_mkdir_component_settles_before_timeout()
{
   for(int parts = 1; parts <= 2; parts++) {
      int started = 0;
      bool confirm = false;
      lftp_api_fs_limits_t asked;
      memset(&asked, 0, sizeof(asked));
      asked.timeout_ms = 20;
      FsLimits lim;
      assert(fs_resolve_limits(asked, &lim).ok());
      long long ctx = 0;
      FsMutateOperation op(new StepwiseMkdirBackend(&started, &confirm), LFTP_API_FS_MKDIR, "t1", "s1", lim, &ctx,
                           1LL << 30);
      FsMutation m;
      m.kind = FsMutation::MAKE_DIR;
      m.path.set(parts == 1 ? "new" : "new/deeper");
      m.parents = true;
      op.Append(m)->label.set("new");
      assert(op.Begin().ok());
      for(int i = 0; i < 20 && started == 0; i++)
         op.Tick();
      assert(op.IsRunning() && started == 1 && op.Info().items_ok == 0);
      usleep(40000);
      confirm = true;
      op.Settle();
      // the last component counts the item; an earlier one starts nothing here
      assert(started == 1);
      assert(op.Info().items_ok == (parts == 1 ? 1 : 0));
      assert(op.CheckTimeout(fs_monotonic_ms()));
      assert(op.Info().state == LFTP_API_FS_FAILED && op.Info().error_code == LFTP_API_ERR_TIMEOUT);
      assert(started == 1);
   }
}

// "\~" is a directory named "~" in the working directory, never the home.
static void test_quoted_tilde()
{
   xstring base, root, home;
   make_base(base);
   at(root, base, "root");
   make_dir(root);
   mk_dir(root, "home");
   mk_file(root, "home/x1", "home");
   mk_dir(root, "~");
   mk_dir(root, "~bob");
   mk_file(root, "~bob/x1");
   mk_dir(root, "dest");
   at(home, root, "home");
   const char *old = getenv("HOME");
   xstring_c saved;
   saved.set(old);
   {
      FsFixture f(root);
      assert(setenv("HOME", home, 1) == 0);   // after: a folder above the home is refused
      static const char *const globs[] = { "\\~/x*", "\\~/x1" };
      for(int i = 0; i < 2; i++) {
         xstring paths;
         mk_file(root, "~/x1", "literal");
         glob_paths(f, glob_params(globs[i]), paths);
         if(strcmp(paths, "./~/x1") != 0)
            (void)fprintf(stderr, "glob %s gave \"%s\"\n", globs[i], paths.get());
         assert(!strcmp(paths, "./~/x1"));
         expect_done(run_rm1(f.fs, f.sid, globs[i], true, false), 1);
         assert(has(root, "home/x1") && !has(root, "~/x1"));
         mk_file(root, "~/x1", "literal");
         expect_done(run_mmv1(f.fs, f.sid, globs[i], "dest"), 1);
         assert(has(root, "home/x1") && !has(root, "~/x1") && content_is(root, "dest/x1", "literal"));
         xstring moved;
         assert(unlink(at(moved, root, "dest/x1")) == 0);
      }
      expect_done(run_rm1(f.fs, f.sid, "\\~bob/x*", true, false), 1);
      assert(!has(root, "~bob/x1") && has(root, "home/x1"));
      static const char *const refused[] = { "\\.\\./x*", "a/\\.\\./x*", "bm\\:x/*", "bm\\:x" };
      for(size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
         const char *one[1] = { refused[i] };
         ApiFsOperation started;
         assert(f.fs.StartRm(f.sid, scan_params(one, 1, true, false), &started).code != LFTP_API_OK);
         assert(f.fs.StartMmv(f.sid, mmv_params(one, 1, "dest", false), &started).code != LFTP_API_OK);
      }
      // unquoted, "~" is the home as before
      expect_done(run_rm1(f.fs, f.sid, "~/x*", true, false), 1);
      assert(!has(root, "home/x1"));
   }
   if(saved)
      assert(setenv("HOME", saved, 1) == 0);
   else
      assert(unsetenv("HOME") == 0);
   remove_all(base);
}

// A tree that holds entries that no local or mock server gives: a redirect, an entry whose type the
// server does not report, and (local) one that cannot be inspected.
//    /pub/t/ok, /pub/t/sub/{s, red, unk}, /pub/dest
class OddTreeBackend : public FsBackend {
public:
   enum { NO_ATTRIBUTES = -1 };
   bool local;
   bool inspect_fails;
   xstring *sent;      // "kind path\n" for every change
   xstring path;
   bool itself;
   bool mutating;
   OddTreeBackend(bool is_local, bool fails, xstring *log)
      : local(is_local), inspect_fails(fails), sent(log), itself(false), mutating(false) {}

   struct Entry {
      const char *dir, *name;
      int type;
   };
   // The entry `i` of this tree: 0 when there is none.
   const Entry *At(int i) const
   {
      static const Entry remote_tree[] = {
         { "", "t", FileInfo::DIRECTORY }, { "", "dest", FileInfo::DIRECTORY },
         { "t", "ok", FileInfo::NORMAL }, { "t", "sub", FileInfo::DIRECTORY },
         { "t/sub", "s", FileInfo::NORMAL }, { "t/sub", "red", FileInfo::REDIRECT },
         { "t/sub", "unk", FileInfo::UNKNOWN }, { 0, 0, 0 }
      };
      static const Entry local_tree[] = {
         { "", "t", FileInfo::DIRECTORY }, { "", "dest", FileInfo::DIRECTORY },
         { "t", "ok", FileInfo::NORMAL }, { "t", "sub", FileInfo::DIRECTORY },
         { "t/sub", "s", FileInfo::NORMAL }, { "t/sub", "unk", NO_ATTRIBUTES }, { 0, 0, 0 }
      };
      const Entry *e = (local ? local_tree : remote_tree) + i;
      return e->name ? e : 0;
   }
   // "" for the session's directory.
   const char *Relative() const
   {
      const char *p = path.get();
      if(!strncmp(p, "/pub/", 5))
         return p + 5;
      return strcmp(p, ".") != 0 && strcmp(p, "/pub") != 0 ? p : "";
   }
   const Entry *Self() const
   {
      for(int i = 0; At(i); i++) {
         xstring full;
         full.setf("%s%s%s", At(i)->dir, *At(i)->dir ? "/" : "", At(i)->name);
         if(!strcmp(full, Relative()))
            return At(i);
      }
      return 0;
   }
   static FileInfo *Info(const char *name, int type)
   {
      FileInfo *fi = new FileInfo(name);
      if(type != NO_ATTRIBUTES)
         fi->SetType(static_cast<FileInfo::type>(type));
      return fi;
   }
   bool IsLocal() const { return local; }
   const char *Protocol() const { return local ? "file" : "sftp"; }
   ApiStatus Resolve(const char *, bool, xstring *) { return ApiStatus::Ok(); }
   ApiStatus StartList(const char *resolved, bool only_itself, bool, unsigned)
   {
      path.set(resolved);
      itself = only_itself;
      mutating = false;
      return ApiStatus::Ok();
   }
   ApiStatus StartRead(const char *, long long) { return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no"); }
   ApiStatus StartMutation(const FsMutation &m)
   {
      sent->appendf("%d %s\n", static_cast<int>(m.kind), m.path.get());
      mutating = true;
      return ApiStatus::Ok();
   }
   fs_poll_t Poll(ApiStatus *error)
   {
      if(mutating || !itself)
         return FS_READY;
      const Entry *e = Self();
      if(!e) {
         *error = ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such file");
         return FS_FAILED;
      }
      if(e->type == NO_ATTRIBUTES && inspect_fails) {
         *error = ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "cannot be inspected");
         return FS_FAILED;
      }
      return FS_READY;
   }
   FileSet *TakeList(bool *was_directory)
   {
      FileSet *set = new FileSet;
      if(itself) {
         const Entry *e = Self();
         if(was_directory)
            *was_directory = e && e->type == FileInfo::DIRECTORY;
         if(e)
            set->Add(Info(e->name, e->type));
         return set;
      }
      if(was_directory)
         *was_directory = true;
      for(int i = 0; At(i); i++) {
         if(!strcmp(At(i)->dir, Relative()))
            set->Add(Info(At(i)->name, At(i)->type));
      }
      return set;
   }
   int Read(char *, int, bool *) { return -1; }
   void Abort() {}
   void GetLocation(xstring_c *cwd, xstring_c *home) const
   {
      if(cwd)
         cwd->set("/pub");
      if(home)
         home->set("/home");
   }
};

class AllowAll : public FsTargetRules {
public:
   ApiStatus Check(const char *, const char *, const char *) const { return ApiStatus::Ok(); }
};

// One change over that tree: what was sent, and the result.
struct OddRun {
   const char *typed;
   const char *rest;      // 0: a plain name
   lftp_api_fs_op_kind_t kind;
   bool recursive;
   long ok, failed;
   const char *sent;      // FsMutation kinds: 1 REMOVE_FILE, 2 REMOVE_DIR, 3 RENAME, 6 CHANGE_MODE
   const char *errors;    // "path code\n" in the order of the item errors
};

static void odd_case(bool local, bool inspect_fails, const OddRun &c)
{
   const FsLimits lim = default_limits(0);
   long long ctx = 0;
   xstring log, errors;
   log.set("");
   errors.set("");
   FsMutateOperation op(new OddTreeBackend(local, inspect_fails, &log), c.kind, "t1", "s1", lim, &ctx, 1LL << 30);
   op.SetScan(c.recursive, false, local ? new AllowAll : 0, "paths");
   if(c.kind == LFTP_API_FS_CHMOD)
      op.SetScanMode(false, 0700);
   if(c.kind == LFTP_API_FS_MMV)
      op.SetDestination("dest", local ? "/pub/dest" : "dest");
   FsScanOperand o;
   o.typed.set(c.typed);
   xstring resolved;
   resolved.setf("%s%s", local ? "/pub/" : "", c.typed);
   o.resolved.set(resolved);
   o.rest.set(c.rest);
   op.AddOperand(o);
   assert(op.Begin().ok());
   for(int i = 0; i < 1000 && op.IsRunning(); i++)
      op.Tick();
   assert(!op.IsRunning());
   for(int i = 0; i < op.ItemErrorCount(); i++)
      errors.appendf("%s %d\n", S(op.ItemErrorAt(i)->path), static_cast<int>(op.ItemErrorAt(i)->code));
   xstring want_sent;
   want_sent.set("");
   for(const char *p = c.sent; *p;) {
      const char *end = strchr(p, '\n');
      // "kind name": a local path is absolute
      want_sent.append(p, 2);
      if(local)
         want_sent.append("/pub/");
      want_sent.append(p + 2, static_cast<size_t>(end - p - 1));
      p = end + 1;
   }
   if(strcmp(log, want_sent) != 0 || strcmp(errors, c.errors) != 0 || op.Info().items_ok != c.ok
      || op.Info().items_failed != c.failed) {
      (void)fprintf(stderr, "%s kind %d %s %s: ok %ld failed %ld\nsent:\n%sitems:\n%s", local ? "local" : "remote",
                    static_cast<int>(c.kind), c.typed, c.rest ? c.rest : "", op.Info().items_ok,
                    op.Info().items_failed, log.get(), errors.get());
   }
   assert(!strcmp(log, want_sent));
   assert(op.Info().items_ok == c.ok && op.Info().items_failed == c.failed);
   assert(!strcmp(errors, c.errors));
   assert(op.ItemErrorCount() == op.Info().items_failed);
}

// A redirect and an entry of unknown type are never sent, each counts once, their siblings are
// changed and the directories above them are left.
static void test_odd_types_are_never_changed()
{
   xstring red, unk, up;
   red.setf("%d", static_cast<int>(LFTP_API_ERR_INVALID_ARGUMENT));
   unk.setf("%d", static_cast<int>(LFTP_API_ERR_REMOTE_PROTOCOL));
   up.setf("%d", static_cast<int>(LFTP_API_ERR_CONFLICT));
   xstring e_tree, e_match, e_flat, e_one;
   e_tree.setf("t/sub/red %s\nt/sub/unk %s\nt/sub %s\nt %s\n", red.get(), unk.get(), up.get(), up.get());
   e_match.setf("t/sub/red %s\nt/sub/unk %s\nt/sub %s\n", red.get(), unk.get(), up.get());
   e_flat.setf("t/sub/red %s\nt/sub/unk %s\n", red.get(), unk.get());
   e_one.setf("t/sub/red %s\n", red.get());
   const OddRun remote[] = {
      { "t", 0, LFTP_API_FS_RM, true, 2, 4, "1 t/ok\n1 t/sub/s\n", e_tree },
      { "t", "*", LFTP_API_FS_RM, true, 2, 3, "1 t/ok\n1 t/sub/s\n", e_match },
      { "t/sub", "*", LFTP_API_FS_RM, false, 1, 2, "1 t/sub/s\n", e_flat },
      { "t/sub", "*", LFTP_API_FS_MMV, false, 1, 2, "3 t/sub/s\n", e_flat },
      { "t", 0, LFTP_API_FS_CHMOD, true, 2, 4, "6 t/ok\n6 t/sub/s\n", e_tree },
      { "t/sub/red", 0, LFTP_API_FS_RM, true, 0, 1, "", e_one },
   };
   for(size_t i = 0; i < sizeof(remote) / sizeof(remote[0]); i++)
      odd_case(false, false, remote[i]);
   // local: an entry with neither type nor mode, whose reason is asked for
   for(int fails = 0; fails < 2; fails++) {
      xstring why, l_tree, l_match, l_flat;
      why.setf("%d", static_cast<int>(fails ? LFTP_API_ERR_POLICY_DENIED : LFTP_API_ERR_REMOTE_PROTOCOL));
      l_tree.setf("t/sub/unk %s\nt/sub %s\nt %s\n", why.get(), up.get(), up.get());
      l_match.setf("t/sub/unk %s\nt/sub %s\n", why.get(), up.get());
      l_flat.setf("t/sub/unk %s\n", why.get());
      const OddRun here[] = {
         { "t", 0, LFTP_API_FS_RM, true, 2, 3, "1 t/ok\n1 t/sub/s\n", l_tree },
         { "t", "*", LFTP_API_FS_RM, true, 2, 2, "1 t/ok\n1 t/sub/s\n", l_match },
         { "t/sub", "*", LFTP_API_FS_RM, false, 1, 1, "1 t/sub/s\n", l_flat },
         { "t/sub", "*", LFTP_API_FS_MMV, false, 1, 1, "3 t/sub/s\n", l_flat },
      };
      for(size_t i = 0; i < sizeof(here) / sizeof(here[0]); i++) {
         // a local walk names its entries below "/pub", as typed below "t"
         odd_case(true, fails != 0, here[i]);
      }
   }
}

// ---------------------------------------------------------------------------
// A given directory and validate-only
// ---------------------------------------------------------------------------

enum given_t { G_RM, G_RM_R, G_MRM, G_MRM_R, G_RMDIR, G_CHMOD, G_CHMOD_R, G_MV, G_MMV, G_LN, G_MKDIR, G_COUNT };

// `a`: the path or pattern (MV: from, LN: target); `b`: MV to, MMV dest_dir, LN link_path, CHMOD mode.
static ApiStatus start_given(FilesystemService &fs, const char *sid, given_t c, const char *a, const char *b,
                             const FsStartOptions *opt, ApiFsOperation *out)
{
   const char *paths[1] = { a };
   if(c == G_MKDIR)
      return fs.StartMkdir(sid, paths_params(paths, 1), out, opt);
   if(c == G_RMDIR)
      return fs.StartRmdir(sid, paths_params(paths, 1), out, opt);
   if(c == G_RM || c == G_RM_R || c == G_MRM || c == G_MRM_R) {
      lftp_api_fs_rm_params_t p = rm_params(paths, 1);
      p.recursive = c == G_RM_R || c == G_MRM_R;
      p.patterns = c == G_MRM || c == G_MRM_R;
      return fs.StartRm(sid, p, out, opt);
   }
   if(c == G_CHMOD || c == G_CHMOD_R) {
      lftp_api_fs_chmod_params_t p = chmod_params(paths, 1, b ? b : "700");
      p.recursive = c == G_CHMOD_R;
      return fs.StartChmod(sid, p, out, opt);
   }
   if(c == G_MV)
      return fs.StartMv(sid, mv_params(a, b), out, opt);
   if(c == G_MMV) {
      lftp_api_fs_mmv_params_t p;
      memset(&p, 0, sizeof(p));
      p.patterns = paths;
      p.pattern_count = 1;
      p.dest_dir = b;
      return fs.StartMmv(sid, p, out, opt);
   }
   return fs.StartLn(sid, ln_params(a, b, true), out, opt);
}

// base/root is allowed; root/a is the given directory, root/b the session's.
static void given_tree(const xstring &base, xstring &root)
{
   join_path(root, base, "root");
   make_dir(root);
   static const char *const sides[] = { "a", "b" };
   for(int i = 0; i < 2; i++) {
      static const char *const dirs[] = { "", "/d", "/e", "/dest" };
      for(size_t k = 0; k < sizeof(dirs) / sizeof(dirs[0]); k++) {
         xstring p;
         p.setf("%s/%s%s", root.get(), sides[i], dirs[k]);
         make_dir(p);
         assert(chmod(p, 0750) == 0);
      }
      static const char *const files[] = { "f1", "f2", "d/x" };
      for(size_t k = 0; k < sizeof(files) / sizeof(files[0]); k++) {
         xstring p;
         p.setf("%s/%s/%s", root.get(), sides[i], files[k]);
         write_text(p, "x");
      }
   }
}

static void local_cd(FsFixture &f, const char *path)
{
   ApiSessionInfo info;
   ApiStatus st = f.sessions.ChangeRemoteDir(f.sid, path, false, &info);
   if(!st.ok())
      (void)fprintf(stderr, "cd %s: %d %s\n", path, static_cast<int>(st.code), S(st.message));
   assert(st.ok());
}

static unsigned local_mode(const char *path)
{
   struct stat sb;
   int rc = stat(path, &sb);
   assert(rc == 0);
   return sb.st_mode & 0777;
}

static void test_given_cwd_local()
{
   static const struct {
      given_t c;
      const char *a, *b, *gone, *made;
   } cases[] = {
      { G_RM, "f1", 0, "f1", 0 },        { G_RM_R, "d", 0, "d", 0 },          { G_MRM, "f*", 0, "f1", 0 },
      { G_MRM_R, "d*", 0, "d", 0 },      { G_RMDIR, "e", 0, "e", 0 },         { G_MV, "f1", "moved", "f1", "moved" },
      { G_MMV, "f*", "dest", "f1", "dest/f1" }, { G_LN, "f1", "lnk", 0, "lnk" }, { G_MKDIR, "new", 0, 0, "new" },
      { G_CHMOD, "f1", "700", 0, 0 },    { G_CHMOD_R, "d", "700", 0, 0 },
   };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      xstring base, root, a, b;
      make_base(base);
      given_tree(base, root);
      join_path(a, root, "a");
      join_path(b, root, "b");
      {
         FsFixture f(root);
         local_cd(f, a);
         FileAccess::Path captured;
         assert(f.sessions.GetRemoteCwdPath(f.sid, &captured).ok());
         local_cd(f, b);
         FsStartOptions opt;
         opt.cwd = &captured;
         ApiFsOperation started;
         const ApiStatus st = start_given(f.fs, f.sid, cases[i].c, cases[i].a, cases[i].b, &opt, &started);
         captured.Set("/nonexistent");   // the caller's object is not referred to
         const ApiFsOperation done = finish_start(f.fs, st, started, started.kind);
         assert(done.state == LFTP_API_FS_DONE && done.items_failed == 0);
         if(cases[i].gone) {
            assert(!path_exists(under(a, cases[i].gone)));
            assert(path_exists(under(b, cases[i].gone)));
         }
         if(cases[i].made) {
            assert(path_exists(under(a, cases[i].made)));
            assert(!path_exists(under(b, cases[i].made)));
         }
         if(cases[i].c == G_CHMOD || cases[i].c == G_CHMOD_R) {
            assert(local_mode(under(a, cases[i].a)) == 0700);
            assert(local_mode(under(b, cases[i].a)) != 0700);
         }
         ApiSessionInfo info;
         assert(f.sessions.GetSession(f.sid, &info).ok());
         assert(!strcmp(S(info.remote_cwd), b));
      }
      remove_all(base);
   }
}

// The given directory is root/a and the session is at or below root/a/b. A given directory
// that is reached through a link is refused whatever the change is.
static void test_given_cwd_local_protected()
{
   static const struct {
      given_t c;
      const char *a, *b;
   } rows[] = {
      { G_RM, "b", 0 },        { G_RMDIR, "b", 0 },     { G_CHMOD, "b", 0 },      { G_CHMOD_R, "b", 0 },
      { G_RM_R, "b", 0 },      { G_RM_R, "./b/", 0 },   { G_MV, "b", "moved" },   { G_MRM, "*", 0 },
      { G_MRM_R, "*", 0 },     { G_MMV, "b*", "dest" },
   };
   // "la" is a link to a
   static const struct {
      const char *given, *session;
      lftp_api_err_t code;
   } spellings[] = {
      { "a", "a/b", LFTP_API_ERR_INVALID_ARGUMENT },
      { "la", "a/b", LFTP_API_ERR_POLICY_DENIED },
      { "a", "a/b/deep", LFTP_API_ERR_INVALID_ARGUMENT },
   };
   for(size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
      for(size_t k = 0; k < sizeof(spellings) / sizeof(spellings[0]); k++) {
         xstring base, root, p, given, session;
         make_base(base);
         join_path(root, base, "root");
         make_dir(root);
         static const char *const dirs[] = { "a", "a/b", "a/b/deep", "a/c", "a/dest" };
         for(size_t n = 0; n < sizeof(dirs) / sizeof(dirs[0]); n++) {
            join_path(p, root, dirs[n]);
            make_dir(p);
         }
         join_path(p, root, "la");
         make_link("a", p);
         join_path(given, root, spellings[k].given);
         join_path(session, root, spellings[k].session);
         {
            FsFixture f(root);
            local_cd(f, session);
            FileAccess::Path captured(given);
            FsStartOptions opt;
            opt.cwd = &captured;
            for(int v = 0; v < 2; v++) {
               opt.validate_only = v != 0;
               ApiFsOperation out;
               const ApiStatus st = start_given(f.fs, f.sid, rows[i].c, rows[i].a, rows[i].b, &opt, &out);
               // what a pattern matches is known, and checked, only when the operation has scanned
               const bool pattern = rows[i].c == G_MRM || rows[i].c == G_MRM_R || rows[i].c == G_MMV;
               lftp_api_err_t code = st.code;
               const bool linked = spellings[k].code == LFTP_API_ERR_POLICY_DENIED;
               if(pattern && !linked) {
                  assert(st.ok());
                  if(v != 0)
                     continue;
                  code = finish_start(f.fs, st, out, out.kind).error_code;
               }
               if(code != spellings[k].code)
                  (void)fprintf(stderr, "row %d given %s session %s: %d %s\n", static_cast<int>(i), spellings[k].given,
                                spellings[k].session, static_cast<int>(code), S(st.message));
               assert(code == spellings[k].code);
            }
            // a sibling is not protected
            opt.validate_only = false;
            ApiFsOperation started;
            const ApiStatus st = start_given(f.fs, f.sid, G_RM_R, "c", 0, &opt, &started);
            const bool linked = spellings[k].code == LFTP_API_ERR_POLICY_DENIED;
            if(linked)
               assert(st.code == LFTP_API_ERR_POLICY_DENIED);
            else
               expect_done(finish_start(f.fs, st, started, LFTP_API_FS_RM), 1);
            assert(path_is_dir(under(root, "a/b/deep")) && path_exists(under(root, "a/c")) == linked
                   && !path_exists(under(root, "a/moved")) && !path_exists(under(root, "a/dest/b")));
         }
         remove_all(base);
      }
   }
}

static xarray_p<ApiFsOperation> &local_operations(FilesystemService &fs)
{
   xarray_p<ApiFsOperation> &list = operation_scratch();
   assert(fs.ListOperations(list).ok());
   return list;
}

// Every change, started and validated, with a given directory that is not canonical.
static void expect_given_refused(FsFixture &f, const char *given)
{
   const FileAccess::Path path(given);
   FsStartOptions opt;
   opt.cwd = &path;
   for(int c = 0; c < G_COUNT; c++) {
      for(int v = 0; v < 2; v++) {
         opt.validate_only = v != 0;
         const given_t g = static_cast<given_t>(c);
         const char *second = g == G_MV || g == G_LN ? "g" : g == G_MMV ? "." : 0;
         ApiFsOperation out;
         const ApiStatus st = start_given(f.fs, f.sid, g, "f1", second, &opt, &out);
         if(st.code != LFTP_API_ERR_POLICY_DENIED || strcmp(S(st.field), "cwd") != 0)
            (void)fprintf(stderr, "given %s, change %d: %d %s %s\n", given, c, static_cast<int>(st.code),
                          S(st.field), S(st.message));
         assert(st.code == LFTP_API_ERR_POLICY_DENIED && !strcmp(S(st.field), "cwd"));
         assert(local_operations(f.fs).count() == 0);
      }
   }
}

static void test_given_cwd_local_refused()
{
   xstring base, root, a, b, out_dir, p, q;
   make_base(base);
   given_tree(base, root);
   join_path(a, root, "a");
   join_path(b, root, "b");
   join_path(out_dir, base, "outside");
   make_dir(out_dir);
   join_path(p, out_dir, "f1");
   write_text(p, "sentinel");
   static const char *const dirs[] = { "p", "p/a", "q", "q/a" };
   for(size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
      join_path(p, root, dirs[i]);
      make_dir(p);
   }
   join_path(p, root, "p/a/f1");
   write_text(p, "x");
   join_path(p, root, "q/a/f1");
   write_text(p, "x");
   {
      FsFixture f(root);
      local_cd(f, a);
      FileAccess::Path captured;
      assert(f.sessions.GetRemoteCwdPath(f.sid, &captured).ok());
      local_cd(f, b);
      FileAccess::Path outside(out_dir), empty;
      FsStartOptions opt;
      for(int v = 0; v < 2; v++) {
         opt.validate_only = v != 0;
         ApiFsOperation out;
         opt.cwd = &outside;
         assert(start_given(f.fs, f.sid, G_RM, "f1", 0, &opt, &out).code == LFTP_API_ERR_POLICY_DENIED);
         opt.cwd = &empty;
         const ApiStatus st = start_given(f.fs, f.sid, G_RM, "f1", 0, &opt, &out);
         assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT && !strcmp(S(st.field), "cwd"));
      }

      // not canonical as written; the first would otherwise be found from the process cwd
      char *process_cwd = getcwd(0, 0);
      assert(process_cwd != 0);
      assert(chdir(root) == 0);
      expect_given_refused(f, "a");
      assert(chdir(process_cwd) == 0);
      free(process_cwd);
      static const char *const spelled[] = { "a/", "./a", "b/../a" };
      for(size_t i = 0; i < sizeof(spelled) / sizeof(spelled[0]); i++)
         expect_given_refused(f, under(root, spelled[i]));
      p.setf("/%s", a.get());
      expect_given_refused(f, p);

      // the captured directory swapped for a link, inside and then outside the roots
      join_path(p, root, "was-a");
      assert(rename(a, p) == 0);
      make_link("b", a);
      expect_given_refused(f, a);
      remove_name(a);
      make_link(out_dir, a);
      expect_given_refused(f, a);
      assert(path_exists(under(out_dir, "f1")) && path_exists(under(b, "f1")));

      // a parent component swapped, then also without the directory below it
      join_path(p, root, "p");
      join_path(q, root, "was-p");
      assert(rename(p, q) == 0);
      make_link("q", p);
      expect_given_refused(f, under(root, "p/a"));
      assert(path_exists(under(root, "q/a/f1")));
      expect_given_refused(f, under(root, "p/gone"));
      assert(!path_exists(under(root, "q/gone")));

      // a directory that is gone: the start is accepted and the item fails, as before
      remove_name(a);
      assert(!path_exists(a));
      for(int v = 0; v < 2; v++) {
         opt.cwd = &captured;
         opt.validate_only = v != 0;
         ApiFsOperation out;
         const ApiStatus st = start_given(f.fs, f.sid, G_RM, "f1", 0, &opt, &out);
         if(v != 0) {
            assert(st.ok());
            continue;
         }
         const ApiFsOperation done = finish_start(f.fs, st, out, LFTP_API_FS_RM);
         assert(done.items_ok == 0 && done.items_failed == 1);
         assert(path_exists(under(b, "f1")));
      }
   }
   remove_all(base);
}

// A directory that was only ever reached by its own name passes, also when the session
// was given it through a link: cd stores the canonical one.
static void test_given_cwd_local_unswapped()
{
   xstring base, root, a, b, la;
   make_base(base);
   given_tree(base, root);
   join_path(a, root, "a");
   join_path(b, root, "b");
   join_path(la, root, "la");
   make_link("a", la);
   {
      FsFixture f(root);
      local_cd(f, la);
      FileAccess::Path captured;
      assert(f.sessions.GetRemoteCwdPath(f.sid, &captured).ok());
      assert(!strcmp(captured.path, a));
      local_cd(f, b);
      FsStartOptions opt;
      opt.cwd = &captured;
      ApiFsOperation started;
      const ApiStatus st = start_given(f.fs, f.sid, G_RM, "f1", 0, &opt, &started);
      expect_done(finish_start(f.fs, st, started, LFTP_API_FS_RM), 1);
      assert(!path_exists(under(a, "f1")) && path_exists(under(b, "f1")));
   }
   remove_all(base);
}

// The check that is made after each resolution, so that a directory swapped between the
// start of the call and the resolution of the operand is still seen.
static void test_given_cwd_backend()
{
   xstring base, root, a, b, p, resolved;
   make_base(base);
   given_tree(base, root);
   join_path(a, root, "a");
   join_path(b, root, "b");
   {
      ApiPolicy policy;
      assert(policy.ClearAllowedLocalDirs().ok());
      assert(policy.AddAllowedLocalDir(root).ok());
      policy.Seal();
      LocalFsBackend plain(policy, a), checked(policy, a);
      checked.RequireCanonicalCwd();
      assert(checked.CheckCwd().ok() && checked.Resolve("f1", false, &resolved).ok());
      join_path(p, root, "was-a");
      assert(rename(a, p) == 0);
      make_link("b", a);
      assert(plain.CheckCwd().ok() && plain.Resolve("f1", false, &resolved).ok());
      join_path(p, b, "f1");
      const char *const operands[] = { "f1", ".", p.get(), "/etc" };
      for(size_t i = 0; i < sizeof(operands) / sizeof(operands[0]); i++) {
         const ApiStatus st = checked.Resolve(operands[i], false, &resolved);
         assert(st.code == LFTP_API_ERR_POLICY_DENIED && !strcmp(S(st.field), "cwd"));
      }
   }
   remove_all(base);
}

// The session's own directory was replaced by a link after its cd. Both what the link leads
// to and the name itself stay protected.
static void test_given_cwd_local_swapped_session()
{
   static const struct {
      const char *session, *moved, *link_to, *given, *victim;
   } cases[] = {
      // only the resolved form of the session's directory (a/b) refuses "b"
      { "s", "was-s", "a/b", "a", "b" },
      // only its text form (x/y) refuses "x": the resolved one is other/y
      { "x/y", "x", "other", "", "x" },
   };
   static const given_t changes[] = { G_RM, G_RM_R, G_MV };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      xstring base, root, p, q, given;
      make_base(base);
      join_path(root, base, "root");
      make_dir(root);
      static const char *const dirs[] = { "s", "a", "a/b", "x", "x/y", "other", "other/y" };
      for(size_t n = 0; n < sizeof(dirs) / sizeof(dirs[0]); n++) {
         join_path(p, root, dirs[n]);
         make_dir(p);
      }
      given.set(cases[i].given[0] ? under(root, cases[i].given) : root.get());
      {
         FsFixture f(root);
         join_path(p, root, cases[i].session);
         local_cd(f, p);
         // "s" goes to "was-s"; for "x/y" its parent goes away
         join_path(p, root, i == 0 ? "s" : "x");
         join_path(q, root, i == 0 ? "was-s" : "was-x");
         assert(rename(p, q) == 0);
         make_link(cases[i].link_to, p);
         const FileAccess::Path path(given);
         FsStartOptions opt;
         opt.cwd = &path;
         for(size_t c = 0; c < sizeof(changes) / sizeof(changes[0]); c++) {
            for(int v = 0; v < 2; v++) {
               opt.validate_only = v != 0;
               ApiFsOperation out;
               const ApiStatus st = start_given(f.fs, f.sid, changes[c], cases[i].victim, "moved", &opt, &out);
               if(st.code != LFTP_API_ERR_INVALID_ARGUMENT)
                  (void)fprintf(stderr, "case %d change %d: %d %s\n", static_cast<int>(i), static_cast<int>(c),
                                static_cast<int>(st.code), S(st.message));
               assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
            }
         }
         assert(path_exists(under(given, cases[i].victim)));
      }
      remove_all(base);
   }
}

// Every change with every operand, each on a tree of its own: validate-only answers as the
// start at that moment does. What it accepts starts; what it refuses is refused alike.
static void test_validate_only_local()
{
   enum { operand_count = 23 };
   int refused = 0, accepted = 0;
   for(int with_cwd = 0; with_cwd < 2; with_cwd++) {
      for(int c = 0; c < G_COUNT; c++) {
         const given_t g = static_cast<given_t>(c);
         const bool two = g == G_MV || g == G_MMV || g == G_LN;
         const bool mode = g == G_CHMOD || g == G_CHMOD_R;
         const int variants = operand_count * (two ? 2 : 1) + (mode ? 3 : 0);
         for(int i = 0; i < variants; i++) {
            xstring base, root, a, b, other, p;
            make_base(base);
            given_tree(base, root);
            join_path(a, root, "a");
            join_path(b, root, "b");
            join_path(other, base, "other");   // allowed, and above neither a nor b
            make_dir(other);
            // by "up" a name leads to a protected directory although its text does not say so
            join_path(p, a, "up");
            make_link("..", p);
            join_path(p, b, "up");
            make_link("..", p);
            const char *const operands[] = { "", "file:x", "..", "../x", "~bob", ".", "/", "~", "f1", "d", "*",
                                             "missing", "/etc", "/etc/passwd", root.get(), base.get(), a.get(),
                                             b.get(), other.get(), "up", "up/a", "up/b", "up/b/f1" };
            typedef char count_matches[sizeof(operands) / sizeof(operands[0]) == operand_count ? 1 : -1];
            (void)sizeof(count_matches);
            const char *x = i < operand_count * 2 ? operands[i % operand_count] : "f1";
            const char *y = 0;
            if(two) {
               y = "other";
               if(i >= operand_count) {
                  x = "f1";
                  y = operands[i % operand_count];
               }
            } else if(i >= operand_count) {
               static const char *const modes[] = { "nonsense", "u+s", "4755" };
               x = "f1";
               y = modes[i - operand_count];
            }
            {
               const char *const roots[] = { root.get(), other.get() };
               RootsFixture f(roots, 2, b);
               const FileAccess::Path captured(a);
               FsStartOptions v;
               v.cwd = with_cwd ? &captured : 0;
               v.validate_only = true;
               FsStartOptions real = v;
               real.validate_only = false;
               ApiFsOperation validated, started;
               const ApiStatus vs = start_given(f.fs, f.sid, g, x, y, &v, &validated);
               assert(!api_has(validated.op_id) && local_operations(f.fs).count() == 0);
               const ApiStatus rs = start_given(f.fs, f.sid, g, x, y, &real, &started);
               if(vs.code != rs.code || strcmp(S(vs.field), S(rs.field)) != 0 || strcmp(S(vs.message), S(rs.message)) != 0)
                  (void)fprintf(stderr, "cwd %d change %d \"%s\" \"%s\": validate %d \"%s\", start %d \"%s\"\n",
                                with_cwd, c, x, y ? y : "", static_cast<int>(vs.code), S(vs.message),
                                static_cast<int>(rs.code), S(rs.message));
               assert(vs.code == rs.code && !strcmp(S(vs.field), S(rs.field)) && !strcmp(S(vs.message), S(rs.message)));
               if(rs.ok()) {
                  accepted++;
                  assert(!strcmp(S(started.op_id), "f1"));   // the validation used no id
                  (void)wait_op(f.fs, "f1");
               } else {
                  refused++;
               }
            }
            remove_all(base);
         }
      }
   }
   assert(refused > 100 && accepted > 100);
}

// The second directory of the path rules, in the forms no mock server has.
static void test_given_cwd_rules()
{
   static const struct {
      const char *path, *cwd, *home, *also;
      lftp_api_err_t code;
   } rows[] = {
      { "b", "/a", "/h", "/a/b", LFTP_API_ERR_INVALID_ARGUMENT },
      { "b", "/a", "/h", "/a/b/deep", LFTP_API_ERR_INVALID_ARGUMENT },
      { "c", "/a", "/h", "/a/b", LFTP_API_OK },
      { "/x", "/a", "/h", "/x/y", LFTP_API_ERR_INVALID_ARGUMENT },
      { "x", "~", "", "/h/u", LFTP_API_ERR_CONFLICT },
      { "x", "/a", "", "~/b", LFTP_API_ERR_CONFLICT },
      // Windows: rooted spellings do not count from the cwd
      { "\\x", "/C:/a", "/C:/h", "/C:/x", LFTP_API_ERR_INVALID_ARGUMENT },
      { "C:/x/y", "/C:/a", "/C:/h", "/C:/x/y/z", LFTP_API_ERR_INVALID_ARGUMENT },
      { "B", "/C:/a", "/C:/h", "/C:/a/b", LFTP_API_ERR_INVALID_ARGUMENT },
      // only the held directory is a Windows one: that mode applies, and "\\x" is rooted
      { "\\x", "/a", "/h", "/C:/x/y", LFTP_API_ERR_INVALID_ARGUMENT },
      // where the held directory is cannot be told
      { "b", "/C:/a", "/C:/h", "/C:/x/y:z", LFTP_API_ERR_CONFLICT },
      // VMS: which of two directories holds the other cannot be seen
      { "b", "DISK$U:[A]", "DISK$U:[A]", "DISK$U:[A.B]", LFTP_API_ERR_CONFLICT },
      { "b", "DISK$U:[A]", "DISK$U:[H]", "DISK$U:[A]", LFTP_API_OK },
   };
   for(size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
      const ApiStatus st = fs_check_mutation_target(rows[i].path, rows[i].cwd, rows[i].home, "paths", rows[i].also);
      if(st.code != rows[i].code)
         (void)fprintf(stderr, "row %d: %d %s\n", static_cast<int>(i), static_cast<int>(st.code), S(st.message));
      assert(st.code == rows[i].code);
   }
   assert(fs_check_ftp_alias("B", "/a", "/h", "paths").ok());
   assert(fs_check_ftp_alias("B", "/a", "/h", "paths", "/a/b/c").code == LFTP_API_ERR_CONFLICT);
   assert(fs_check_ftp_alias("B", "/a", "/h", "paths", "~/b").ok());
   assert(fs_check_ftp_alias("/H/B", "/a", "/h", "paths", "~/b").code == LFTP_API_ERR_CONFLICT);
}

// ---------------------------------------------------------------------------
// Pause, resume and owned operations
// ---------------------------------------------------------------------------

static void sleep_ms(long ms)
{
   struct timespec d;
   d.tv_sec = ms / 1000;
   d.tv_nsec = (ms % 1000) * 1000000L;
   nanosleep(&d, 0);
}

static void steps(FilesystemService &fs, int n)
{
   for(int i = 0; i < n; i++)
      fs_step(fs);
}

static int count_names(const xstring &dir)
{
   DIR *d = opendir(dir);
   assert(d != 0);
   int n = 0;
   while(const struct dirent *e = readdir(d)) {
      if(strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
         n++;
   }
   closedir(d);
   return n;
}

static ApiFsOperation record(FilesystemService &fs, const char *id)
{
   ApiFsOperation op;
   assert(fs.GetOperation(id, &op).ok());
   return op;
}

static void start_local_list(FsFixture &f, xstring &id, long timeout_ms = 0)
{
   lftp_api_fs_list_params_t p = list_params(0);
   p.limits.timeout_ms = timeout_ms;
   ApiFsOperation op;
   assert(f.fs.StartList(f.sid, p, &op).ok());
   id.set(S(op.op_id));
}

static void test_pause_states()
{
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, 3, "f");
   {
      FsFixture f(root);
      assert(f.fs.PauseOperation(0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.PauseOperation("").code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.ResumeOperation("").code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.CancelOwnedOperation("").code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.ReleaseOwnedOperation("").code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(f.fs.PauseOperation("f99").code == LFTP_API_ERR_NOT_FOUND);
      assert(f.fs.ResumeOperation("f99").code == LFTP_API_ERR_NOT_FOUND);
      assert(f.fs.CancelOwnedOperation("f99").code == LFTP_API_ERR_NOT_FOUND);
      assert(f.fs.ReleaseOwnedOperation("f99").code == LFTP_API_ERR_NOT_FOUND);
      assert(!f.fs.IsPaused(0) && !f.fs.IsPaused("") && !f.fs.IsPaused("f99"));

      xstring id;
      start_local_list(f, id);
      assert(!f.fs.IsPaused(id));
      assert(f.fs.ResumeOperation(id).code == LFTP_API_ERR_CONFLICT);
      assert(f.fs.PauseOperation(id).ok() && f.fs.IsPaused(id));
      assert(f.fs.PauseOperation(id).code == LFTP_API_ERR_CONFLICT);
      steps(f.fs, 20);
      assert(record(f.fs, id).state == LFTP_API_FS_RUNNING && record(f.fs, id).entry_count == 0);
      // paused is still running: no release
      assert(f.fs.ReleaseOperation(id).code == LFTP_API_ERR_CONFLICT);
      assert(f.fs.ResumeOperation(id).ok() && !f.fs.IsPaused(id));
      assert(f.fs.ResumeOperation(id).code == LFTP_API_ERR_CONFLICT);
      assert(wait_op(f.fs, id).state == LFTP_API_FS_DONE);
      // an ended one is neither
      assert(f.fs.PauseOperation(id).code == LFTP_API_ERR_CONFLICT);
      assert(f.fs.ResumeOperation(id).code == LFTP_API_ERR_CONFLICT);

      // cancelled while paused: CANCELLED inside the call, and not paused any more
      start_local_list(f, id);
      assert(f.fs.PauseOperation(id).ok());
      assert(f.fs.CancelOperation(id).ok());
      assert(record(f.fs, id).state == LFTP_API_FS_CANCELLED && !f.fs.IsPaused(id));
      assert(f.fs.ResumeOperation(id).code == LFTP_API_ERR_CONFLICT);
      assert(f.fs.ReleaseOperation(id).ok());

      // and by the release of the session, when that cancels
      start_local_list(f, id);
      assert(f.fs.PauseOperation(id).ok());
      f.fs.ReleaseSession(f.sid, false);
      assert(f.fs.IsPaused(id));
      f.fs.ReleaseSession(f.sid, true);
      assert(record(f.fs, id).state == LFTP_API_FS_CANCELLED);
      // destroyed with a paused one in it
      start_local_list(f, id);
      assert(f.fs.PauseOperation(id).ok());
   }
   remove_all(base);
}

// A paused rm -r of a local tree removes nothing more, however many steps run.
static void test_pause_local_rm()
{
   xstring base, root, tree;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(tree, root, "tree");
   make_dir(tree);
   add_files(tree, 200, "f");
   {
      FsFixture f(root);
      const char *paths[1] = { "tree" };
      lftp_api_fs_rm_params_t p;
      memset(&p, 0, sizeof(p));
      p.paths = paths;
      p.path_count = 1;
      p.recursive = 1;
      ApiFsOperation op;
      assert(f.fs.StartRm(f.sid, p, &op).ok());
      xstring id;
      id.set(S(op.op_id));
      for(int i = 0; i < 1000 && record(f.fs, id).items_ok == 0; i++)
         fs_step(f.fs);
      const long done = record(f.fs, id).items_ok;
      assert(done > 0 && done < 201);
      assert(f.fs.PauseOperation(id).ok());
      assert(f.fs.NextDeadlineMs() == -1);   // nothing is in flight
      const int left = count_names(tree);
      steps(f.fs, 200);
      assert(count_names(tree) == left && record(f.fs, id).items_ok == done);
      assert(record(f.fs, id).state == LFTP_API_FS_RUNNING);
      assert(f.fs.ResumeOperation(id).ok());
      assert(f.fs.NextDeadlineMs() != -1);
      op = wait_op(f.fs, id);
      assert(op.state == LFTP_API_FS_DONE && op.items_ok == 201 && op.items_failed == 0);
      assert(count_names(root) == 0);
   }
   remove_all(base);
}

// Nothing runs by itself on a local file system: the clock of a paused operation
// stands, and after the resume it has the time it had left.
static void test_pause_local_clock()
{
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, 3, "f");
   {
      FsFixture f(root);
      assert(f.fs.NextDeadlineMs() == -1);
      xstring id, other;
      const long long t0 = fs_monotonic_ms();
      start_local_list(f, id, 1000);
      const long long deadline = f.fs.NextDeadlineMs();
      assert(deadline >= t0 + 1000 && deadline <= fs_monotonic_ms() + 1000);
      start_local_list(f, other, 500);
      assert(f.fs.NextDeadlineMs() < deadline);   // the nearest one
      assert(f.fs.CancelOperation(other).ok());
      assert(f.fs.NextDeadlineMs() == deadline);
      sleep_ms(300);
      const long long before_pause = fs_monotonic_ms();
      assert(f.fs.PauseOperation(id).ok());
      const long long after_pause = fs_monotonic_ms();
      assert(f.fs.NextDeadlineMs() == -1);
      sleep_ms(900);   // past the time limit
      steps(f.fs, 3);
      assert(record(f.fs, id).state == LFTP_API_FS_RUNNING);
      const long long before_resume = fs_monotonic_ms();
      assert(f.fs.ResumeOperation(id).ok());
      const long long after_resume = fs_monotonic_ms();
      // what was left at the pause, whatever the scheduler did between the calls
      const long long resumed_deadline = f.fs.NextDeadlineMs();
      assert(resumed_deadline - after_resume <= deadline - before_pause);
      assert(resumed_deadline - before_resume >= deadline - after_pause);
      assert(wait_op(f.fs, id).state == LFTP_API_FS_DONE);
      assert(f.fs.NextDeadlineMs() == -1);

      // an operation whose time is up when it is paused is not kept for ever
      start_local_list(f, other, 1);
      sleep_ms(5);
      assert(f.fs.PauseOperation(other).ok());
      steps(f.fs, 1);
      const ApiFsOperation op = record(f.fs, other);
      assert(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT && !f.fs.IsPaused(other));
   }
   remove_all(base);
}

static void test_pause_limits()
{
   xstring base, root;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   add_files(root, 3, "f");
   {
      FsFixture f(root);
      xstring paused[16], running[16], extra;
      ApiFsOperation op;
      for(int i = 0; i < 16; i++) {
         start_local_list(f, paused[i]);
         assert(f.fs.PauseOperation(paused[i]).ok());
      }
      // the paused ones do not count among the running ones
      for(int i = 0; i < 16; i++)
         start_local_list(f, running[i]);
      assert(f.fs.StartList(f.sid, list_params(0), &op).code == LFTP_API_ERR_RATE_LIMITED);
      const ApiStatus st = f.fs.ResumeOperation(paused[0]);
      assert(st.code == LFTP_API_ERR_RATE_LIMITED);
      assert(f.fs.IsPaused(paused[0]) && record(f.fs, paused[0]).state == LFTP_API_FS_RUNNING);
      // pausing one makes room for another
      assert(f.fs.PauseOperation(running[0]).ok());
      assert(f.fs.ResumeOperation(paused[0]).ok());
      assert(f.fs.ResumeOperation(running[0]).code == LFTP_API_ERR_RATE_LIMITED);
      assert(wait_op(f.fs, paused[0]).state == LFTP_API_FS_DONE);
      assert(f.fs.ResumeOperation(running[0]).ok());
      for(int i = 0; i < 16; i++)
         assert(wait_op(f.fs, running[i]).state == LFTP_API_FS_DONE);
      // the paused ones are still held: 64 in all
      int held = held_operations(f);
      assert(held == 32);
      for(; held < 64; held++) {
         start_local_list(f, extra);
         assert(f.fs.PauseOperation(extra).ok());
      }
      assert(f.fs.StartList(f.sid, list_params(0), &op).code == LFTP_API_ERR_RATE_LIMITED);
      assert(f.fs.ResumeOperation(paused[1]).ok());
      assert(wait_op(f.fs, paused[1]).state == LFTP_API_FS_DONE);
   }
   remove_all(base);
}

// The operation `started` names belongs to a job: callers may read it, not end or
// drop it. Then the owner does both.
static void check_owned(FsFixture &f, const ApiStatus &st, const ApiFsOperation &started)
{
   assert(st.ok());
   const char *id = S(started.op_id);
   xarray_p<ApiFsEntry> &entries = entry_scratch();
   xarray_p<ApiFsItemError> &errors = error_scratch();
   for(int ended = 0; ended < 2; ended++) {
      const ApiStatus cancel = f.fs.CancelOperation(id);
      const ApiStatus release = f.fs.ReleaseOperation(id);
      assert(cancel.code == LFTP_API_ERR_CONFLICT && release.code == LFTP_API_ERR_CONFLICT);
      assert(!strcmp(S(cancel.field), "op_id") && !strcmp(S(cancel.message), "operation belongs to a job"));
      assert(!strcmp(S(release.field), "op_id") && !strcmp(S(release.message), "operation belongs to a job"));
      assert(f.fs.GetEntries(id, 0, 0, entries).ok() && f.fs.GetItemErrors(id, errors).ok());
      if(!ended) {
         assert(record(f.fs, id).state == LFTP_API_FS_RUNNING);
         assert(f.fs.ReleaseOwnedOperation(id).code == LFTP_API_ERR_CONFLICT);   // running
         assert(f.fs.PauseOperation(id).ok() && f.fs.ResumeOperation(id).ok());
         assert(f.fs.CancelOwnedOperation(id).ok());
         assert(record(f.fs, id).state == LFTP_API_FS_CANCELLED);
         assert(f.fs.CancelOwnedOperation(id).code == LFTP_API_ERR_CONFLICT);
      }
   }
   assert(f.fs.ReleaseOwnedOperation(id).ok());
   ApiFsOperation gone;
   assert(f.fs.GetOperation(id, &gone).code == LFTP_API_ERR_NOT_FOUND);
}

static void test_owned_operations()
{
   xstring base, root, file, dir;
   make_base(base);
   join_path(root, base, "root");
   make_dir(root);
   join_path(file, root, "a");
   make_file(file);
   join_path(dir, root, "d");
   make_dir(dir);
   {
      FsFixture f(root);
      FsStartOptions opt;
      opt.owned = true;
      ApiFsOperation op;
      const char *fresh[1] = { "new" };
      const char *a[1] = { "a" };
      const char *d[1] = { "d" };
      check_owned(f, f.fs.StartMkdir(f.sid, paths_params(fresh, 1), &op, &opt), op);
      check_owned(f, f.fs.StartRmdir(f.sid, paths_params(d, 1), &op, &opt), op);
      lftp_api_fs_rm_params_t rm;
      memset(&rm, 0, sizeof(rm));
      rm.paths = a;
      rm.path_count = 1;
      check_owned(f, f.fs.StartRm(f.sid, rm, &op, &opt), op);
      rm.recursive = 1;
      rm.paths = d;
      check_owned(f, f.fs.StartRm(f.sid, rm, &op, &opt), op);
      check_owned(f, f.fs.StartChmod(f.sid, chmod_params(a, 1, "600"), &op, &opt), op);
      lftp_api_fs_mv_params_t mv;
      memset(&mv, 0, sizeof(mv));
      mv.from = "a";
      mv.to = "b";
      check_owned(f, f.fs.StartMv(f.sid, mv, &op, &opt), op);
      lftp_api_fs_mmv_params_t mmv;
      memset(&mmv, 0, sizeof(mmv));
      const char *pattern[1] = { "a*" };
      mmv.patterns = pattern;
      mmv.pattern_count = 1;
      mmv.dest_dir = "d";
      check_owned(f, f.fs.StartMmv(f.sid, mmv, &op, &opt), op);
      check_owned(f, f.fs.StartLn(f.sid, ln_params("a", "l", true), &op, &opt), op);
      // all were cancelled before a step: nothing was done
      assert(count_names(root) == 2 && count_names(dir) == 0);

      // validate-only makes nothing to own
      opt.validate_only = true;
      assert(f.fs.StartMkdir(f.sid, paths_params(fresh, 1), &op, &opt).ok() && held_operations(f) == 0);
      opt.validate_only = false;

      // the owner's functions are for owned operations only
      assert(f.fs.StartMkdir(f.sid, paths_params(fresh, 1), &op).ok());
      xstring plain;
      plain.set(S(op.op_id));
      assert(f.fs.CancelOwnedOperation(plain).code == LFTP_API_ERR_CONFLICT);
      assert(record(f.fs, plain).state == LFTP_API_FS_RUNNING);
      assert(wait_op(f.fs, plain).state == LFTP_API_FS_DONE);
      assert(f.fs.ReleaseOwnedOperation(plain).code == LFTP_API_ERR_CONFLICT);
      assert(f.fs.ReleaseOperation(plain).ok());

      // the release of the session reaches them too, paused or not
      assert(f.fs.StartRm(f.sid, rm, &op, &opt).ok());
      xstring running, paused;
      running.set(S(op.op_id));
      assert(f.fs.StartRm(f.sid, rm, &op, &opt).ok());
      paused.set(S(op.op_id));
      assert(f.fs.PauseOperation(paused).ok());
      f.fs.ReleaseSession(f.sid, true);
      assert(record(f.fs, running).state == LFTP_API_FS_CANCELLED);
      assert(record(f.fs, paused).state == LFTP_API_FS_CANCELLED);
   }
   remove_all(base);
}

static const char *g_only = 0;
// ---- a name for a folder which lies inside another folder -----------------

static const int change_count = 12;

// One change of `path`, as what it answers: the refusal of the start, or the end
// of the operation. The session's directory holds a file "x".
static void change_outcome(FilesystemService &fs, const char *sid, int change, const char *path, xstring &out)
{
   const char *paths[1] = { path };
   lftp_api_fs_rm_params_t rm = rm_params(paths, 1);
   lftp_api_fs_chmod_params_t mode = chmod_params(paths, 1, "700");
   ApiFsOperation started;
   ApiStatus st;
   switch(change) {
   case 0: st = fs.StartRm(sid, rm, &started); break;
   case 1: st = fs.StartRmdir(sid, paths_params(paths, 1), &started); break;
   case 2: rm.recursive = 1; st = fs.StartRm(sid, rm, &started); break;
   case 3: st = fs.StartChmod(sid, mode, &started); break;
   case 4: mode.recursive = 1; st = fs.StartChmod(sid, mode, &started); break;
   case 5: st = fs.StartMv(sid, mv_params(path, "moved-away"), &started); break;
   case 6: st = fs.StartMv(sid, mv_params("x", path), &started); break;
   case 7: st = fs.StartMv(sid, mv_params("x", path, true), &started); break;
   case 8: st = fs.StartMkdir(sid, paths_params(paths, 1), &started); break;
   case 9: st = fs.StartMkdir(sid, paths_params(paths, 1, true), &started); break;
   case 10: st = fs.StartLn(sid, ln_params("x", path, true), &started); break;
   default: st = fs.StartLn(sid, ln_params("x", path, false), &started); break;
   }
   if(!st.ok()) {
      out.setf("start %d %s", static_cast<int>(st.code), S(st.message));
      return;
   }
   const ApiFsOperation op = wait_op(fs, S(started.op_id));
   out.setf("op %d %d %ld %ld %s", static_cast<int>(op.state), static_cast<int>(op.error_code), op.items_ok,
            op.items_failed, S(op.error_message));
   assert(fs.ReleaseOperation(S(started.op_id)).ok());
}

// The first `count` changes of `name` are refused as those of `real` are.
static void check_as_folder(FilesystemService &fs, const char *sid, const char *name, const char *real,
                            int count = change_count)
{
   const xstring spelled(name), folder(real);
   for(int change = 0; change < count; change++) {
      // a target with a trailing "/" is a directory to move into, not the name
      if((change == 6 || change == 7) && spelled.ends_with("/"))
         continue;
      xstring got, want, done;
      change_outcome(fs, sid, change, spelled, got);
      change_outcome(fs, sid, change, folder, want);
      done.setf("op %d ", static_cast<int>(LFTP_API_FS_DONE));
      if(strcmp(got, want) != 0 || got.begins_with(done)) {
         (void)fprintf(stderr, "change %d of '%s': %s (of '%s': %s)\n", change, spelled.get(), got.get(),
                       folder.get(), want.get());
         assert(!"a name of a folder is not handled as the folder");
      }
   }
}

// The listing of `path` holds `entry`, and `path` itself is a directory.
static void check_shows(FilesystemService &fs, const char *sid, const char *path, const char *entry)
{
   for(int itself = 0; itself < 2; itself++) {
      ApiFsOperation started;
      ApiStatus st = fs.StartList(sid, list_params(path, itself != 0), &started);
      if(!st.ok())
         (void)fprintf(stderr, "list %s: %s\n", path, S(st.message));
      assert(st.ok());
      const ApiFsOperation op = wait_op(fs, S(started.op_id));
      assert(op.state == LFTP_API_FS_DONE);
      xarray_p<ApiFsEntry> &listed = entry_scratch();
      assert(fs.GetEntries(S(started.op_id), 0, 0, listed).ok());
      if(itself) {
         if(listed.count() != 1 || listed[0]->type != LFTP_API_FS_TYPE_DIRECTORY)
            (void)fprintf(stderr, "'%s' itself is not shown as a directory\n", path);
         assert(listed.count() == 1 && listed[0]->type == LFTP_API_FS_TYPE_DIRECTORY);
      } else {
         assert(find_entry(listed, entry) != 0);
      }
      assert(fs.ReleaseOperation(S(started.op_id)).ok());
   }
}

static bool link_leads_to(const char *path, const char *target)
{
   char buf[512];
   const ssize_t n = readlink(path, buf, sizeof(buf) - 1);
   if(n < 0)
      return false;
   buf[n] = 0;
   return !strcmp(buf, target);
}

// A folder R and a second one, given as R/pub, which is a link to S: the name
// stands for S however it is spelled, and the link is never acted on.
static void test_name_inside_folder()
{
   xstring base, r, s, l, pub, p, spelled;
   make_base(base);
   join_path(r, base, "r");
   make_dir(r);
   join_path(s, base, "s");
   make_dir(s);
   join_path(p, s, "keep");
   write_text(p, "k");
   join_path(p, s, "sub");
   make_dir(p);
   join_path(p, r, "x");
   write_text(p, "x");
   join_path(pub, r, "pub");
   make_link(s, pub);
   join_path(p, r, "self");
   make_link(".", p);
   join_path(l, base, "l");
   make_link(r, l);
   {
      const char *roots[] = { r.get(), pub.get(), l.get() };
      RootsFixture f(roots, 3, r);
      xstring doubled, through;
      doubled.setf("%s//./pub", r.get());
      through.setf("%s/pub", l.get());
      const char *names[] = { pub.get(), "pub", "./pub", "pub/", doubled.get(), through.get(), "self/pub" };
      for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
         check_shows(f.fs, f.sid, names[i], "keep");
         check_as_folder(f.fs, f.sid, names[i], s);
      }
      assert(link_leads_to(pub, s));
      assert(path_exists(under(s, "keep")) && path_is_dir(under(s, "sub")) && path_exists(under(r, "x")));

      // entries below the name
      expect_done(run_mkdir(f.fs, f.sid, under(pub, "made")), 1);
      expect_done(run_mv(f.fs, f.sid, "x", "pub/"), 1);
      assert(path_exists(under(s, "x")));
      expect_done(run_mv(f.fs, f.sid, "pub/x", under(pub, "made/x")), 1);
      expect_done(run_rm(f.fs, f.sid, under(pub, "made/x")), 1);
      expect_done(run_rmdir(f.fs, f.sid, "pub/made"), 1);
      assert(!path_exists(under(s, "made")) && link_leads_to(pub, s));

      // whatever is put at the name from outside, the name still means the folder
      assert(unlink(pub) == 0);
      make_dir(pub);
      join_path(p, pub, "other");
      write_text(p, "o");
      check_shows(f.fs, f.sid, pub, "keep");
      join_path(p, r, "x");
      write_text(p, "x");
      check_as_folder(f.fs, f.sid, pub, s);
      assert(path_exists(under(r, "pub/other")) && path_exists(under(s, "keep")));
   }
   remove_all(base);
}

// The name was given through a link of the directory above it, which is no
// folder: the real directory and the last component are the name too.
static void test_name_through_linked_parent()
{
   xstring base, r, s, l, p, name;
   make_base(base);
   join_path(r, base, "r");
   make_dir(r);
   join_path(s, base, "s");
   make_dir(s);
   join_path(p, s, "keep");
   write_text(p, "k");
   join_path(p, r, "x");
   write_text(p, "x");
   join_path(p, r, "pub");
   make_link(s, p);
   join_path(l, base, "l");
   make_link(r, l);
   name.setf("%s/pub", l.get());
   {
      const char *roots[] = { r.get(), name.get() };
      RootsFixture f(roots, 2, r);
      xstring direct;
      direct.setf("%s/pub", r.get());
      const char *names[] = { direct.get(), "pub", name.get() };
      for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
         check_shows(f.fs, f.sid, names[i], "keep");
         check_as_folder(f.fs, f.sid, names[i], s);
      }
      assert(link_leads_to(direct, s) && path_exists(under(s, "keep")));
   }
   remove_all(base);
}

// A directory which holds a name of a folder is changed no more than one which
// holds a folder; a name found by a pattern, or made as the target of mmv, is
// refused like the folder.
static void test_directory_above_name()
{
   xstring base, r, s, pub, real, p;
   make_base(base);
   join_path(r, base, "r");
   make_dir(r);
   join_path(s, base, "s");
   make_dir(s);
   join_path(p, s, "keep");
   write_text(p, "k");
   join_path(p, r, "x");
   write_text(p, "x");
   // d/e/pub is a name, n/e/real is a folder of its own
   static const char *const dirs[] = { "d", "d/e", "n", "n/e", "n/e/real", "real", "o", "o/pub" };
   for(size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
      join_path(p, r, dirs[i]);
      make_dir(p);
   }
   join_path(pub, r, "d/e/pub");
   make_link(s, pub);
   xstring deep, top;
   join_path(deep, r, "n/e/real");
   join_path(top, r, "real");
   join_path(real, r, "pub");
   make_link(s, real);
   {
      const char *roots[] = { r.get(), pub.get(), deep.get(), top.get(), real.get() };
      RootsFixture f(roots, 5, r);
      // rm, rmdir, rm -r, chmod, chmod -R and mv of the directory
      check_as_folder(f.fs, f.sid, "d", "n", 6);
      check_as_folder(f.fs, f.sid, "d/e", "n/e", 6);
      assert(link_leads_to(pub, s) && path_exists(under(s, "keep")));

      // found by a pattern: rm, and rm -r
      for(int recursive = 0; recursive < 2; recursive++) {
         const ApiFsOperation by_name = run_rm1(f.fs, f.sid, "pu*", true, recursive != 0);
         const ApiFsOperation by_folder = run_rm1(f.fs, f.sid, "rea*", true, recursive != 0);
         assert(by_folder.state == LFTP_API_FS_FAILED);
         assert(by_name.state == by_folder.state && by_name.error_code == by_folder.error_code);
         assert(by_name.items_ok == 0 && by_name.items_failed == by_folder.items_failed);
      }
      assert(link_leads_to(real, s) && path_is_dir(top));

      // the target of mmv, also when the link has been removed from outside
      assert(unlink(real) == 0);
      const ApiFsOperation op = run_mmv1(f.fs, f.sid, "o/pu*", ".");
      expect_failed(op, LFTP_API_ERR_POLICY_DENIED, 0, 1);
      assert(path_is_dir(under(r, "o/pub")) && !path_exists(real));
   }
   remove_all(base);
}

static void soft_check(bool ok, const char *what, int &failed)
{
   if(!ok) {
      (void)fprintf(stderr, "another spelling: %s\n", what);
      failed++;
   }
}

static bool resolves_to(const ApiPolicy &policy, const char *path, const char *want)
{
   xstring_c canon;
   return policy.ValidateLocalPath(path, &canon).ok() && !strcmp(canon, want);
}

// R/pub leads through R/a to S, and R/self to R. The name stands for S also
// where it is reached through another spelling of R, whatever has become of what
// it led through, and no directory is made where a name is.
static void test_name_by_another_spelling()
{
   xstring base, r, s, a, pub, p, deep, file;
   make_base(base);
   join_path(r, base, "r");
   make_dir(r);
   join_path(s, base, "s");
   make_dir(s);
   join_path(file, s, "f");
   write_text(file, "s");
   join_path(a, r, "a");
   make_link(s, a);
   join_path(pub, r, "pub");
   make_link(a, pub);
   join_path(p, r, "self");
   make_link(".", p);
   join_path(p, r, "via");
   make_link("pub/f", p);
   join_path(deep, r, "d");
   make_dir(deep);
   join_path(p, deep, "pub");
   make_link(s, p);
   {
      xstring deep_pub;
      join_path(deep_pub, deep, "pub");
      const char *roots[] = { r.get(), pub.get(), deep_pub.get() };
      RootsFixture f(roots, 3, r);
      int failed = 0;

      // what the name led through is replaced by a directory
      assert(unlink(a) == 0);
      make_dir(a);
      join_path(p, a, "f");
      write_text(p, "a");
      soft_check(resolves_to(f.policy, under(r, "pub/f"), file), "R/pub/f", failed);
      soft_check(resolves_to(f.policy, under(r, "self/pub/f"), file), "R/self/pub/f", failed);
      soft_check(resolves_to(f.policy, under(r, "via"), file), "a link to pub/f", failed);
      soft_check(resolves_to(f.policy, under(r, "self/pub"), s), "R/self/pub", failed);
      expect_done(run_rm(f.fs, f.sid, "self/pub/f"), 1);
      soft_check(!path_exists(file) && path_exists(under(a, "f")), "rm self/pub/f", failed);

      // the link of the name is gone
      assert(unlink(pub) == 0);
      expect_done(run_mkdir(f.fs, f.sid, "self/pub/x", true), 1);
      soft_check(!path_exists(pub), "mkdir -p self/pub/x made R/pub", failed);
      soft_check(path_is_dir(under(s, "x")), "mkdir -p self/pub/x", failed);

      // and so is the directory which held it
      assert(unlink(under(deep, "pub")) == 0 && rmdir(deep) == 0);
      const ApiFsOperation op = run_mkdir(f.fs, f.sid, "self/d/pub/x", true);
      soft_check(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_POLICY_DENIED,
                 "mkdir -p self/d/pub/x is not refused", failed);
      soft_check(!path_exists(under(deep, "pub")), "mkdir -p self/d/pub/x made R/d/pub", failed);
      assert(failed == 0);
   }
   remove_all(base);
}

#define RUN(t) \
   do { \
      if(!g_only || !strcmp(g_only, #t)) \
         t(); \
   } while(0)

int main(int argc, char **argv)
{
   private_home(argv);
   // `api-fs-local NAME` runs only the test NAME
   if(argc >= 2)
      g_only = argv[1];
   static char fallback_prog[] = "api-fs-local";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   FileAccess::ClassInit();
   // Never touch ~/.local/share/lftp/bookmarks from unit tests.
   assert(ResMgr::Set("bmk:auto-sync", 0, "no") == 0);
   RUN(test_operand_rules);
   RUN(test_mutation_grid);
   RUN(test_errno_mapping);
   RUN(test_confined_dir_walk);
   RUN(test_open_dir_step);
   RUN(test_local_listing);
   RUN(test_local_home_expansion);
   RUN(test_local_listing_unreadable_entry);
   RUN(test_local_listing_is_batched);
   RUN(test_local_listing_swap);
   RUN(test_list_operation);
   RUN(test_list_itself_of_root);
   RUN(test_listed_path_is_a_valid_operand);
   RUN(test_list_limits);
   RUN(test_context_result_memory);
   RUN(test_operation_lifecycle);
   RUN(test_operation_timeout);
   RUN(test_session_events);
   RUN(test_list_walks_again_at_tick);
   RUN(test_list_unreadable_entries);
   RUN(test_local_scan_limit);
   RUN(test_list_scan_is_bounded);
   RUN(test_start_entry_of_itself);
   RUN(test_memory_limit_for_inspection);
   RUN(test_scan_bytes_are_a_lower_bound);
   RUN(test_large_directory_ticks);
   RUN(test_find);
   RUN(test_find_does_not_follow_links);
   RUN(test_find_unreadable_subdirectory);
   RUN(test_find_unreadable_entries);
   RUN(test_find_at_the_root);
   RUN(test_du);
   RUN(test_glob);
   RUN(test_walk_memory_limit);
   RUN(test_walk_cancel_and_teardown);
   RUN(test_scan_states_what_it_saw);
   RUN(test_pattern_walk_starts_and_inspects);
   RUN(test_glob_quoting);
   RUN(test_glob_missing_base);
   RUN(test_cut_is_reported_when_room_grows);
   RUN(test_walk_holds_and_releases_memory);
   RUN(test_walk_timeout);
   RUN(test_cat_content);
   RUN(test_cat_arguments);
   RUN(test_cat_refuses_what_is_not_a_file);
   RUN(test_cat_swap);
   RUN(test_cat_swap_race);
   RUN(test_cat_progress_and_memory);
   RUN(test_cat_memory_limits);
   RUN(test_ftp_alias_and_path_corrections);
   RUN(test_mutation_basics);
   RUN(test_partial_failure);
   RUN(test_refused_targets);
   RUN(test_refused_roots);
   RUN(test_symlinked_home);
   RUN(test_root_through_link);
   RUN(test_name_inside_folder);
   RUN(test_name_through_linked_parent);
   RUN(test_directory_above_name);
   RUN(test_name_by_another_spelling);
   RUN(test_mv_and_ln_targets);
   RUN(test_chmod_modes);
   RUN(test_chmod_special_bits_swap);
   RUN(test_mutation_swap);
   RUN(test_mutation_swap_target_walk);
   RUN(test_chmod_without_nofollow_support);
   RUN(test_mutation_arguments);
   RUN(test_mutation_settles_before_timeout);
   RUN(test_http_rm_takes_plain_files_only);
   RUN(test_recursive_rm);
   RUN(test_recursive_rm_swap);
   RUN(test_nothing_changes_before_the_scan_ends);
   RUN(test_failed_child_protects_parent);
   RUN(test_mrm_matches);
   RUN(test_mmv);
   RUN(test_recursive_chmod);
   RUN(test_recursive_cancel);
   RUN(test_duplicate_operands);
   RUN(test_ftp_alias_leaf);
   RUN(test_mkdir_component_settles_before_timeout);
   RUN(test_quoted_tilde);
   RUN(test_odd_types_are_never_changed);
   RUN(test_given_cwd_rules);
   RUN(test_given_cwd_local);
   RUN(test_given_cwd_local_protected);
   RUN(test_given_cwd_local_refused);
   RUN(test_given_cwd_local_unswapped);
   RUN(test_given_cwd_backend);
   RUN(test_given_cwd_local_swapped_session);
   RUN(test_validate_only_local);
   RUN(test_pause_states);
   RUN(test_pause_local_rm);
   RUN(test_pause_local_clock);
   RUN(test_pause_limits);
   RUN(test_owned_operations);
   return 0;
}
