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
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/ConfinedDir.h"
#include "api/FsPath.h"
#include "xstring.h"

char *program_name;

using namespace lftp_api;

static int count_open_descriptors()
{
   int n = 0;
   for(int fd = 0; fd < 1024; fd++) {
      if(fcntl(fd, F_GETFD) != -1)
         n++;
   }
   return n;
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

int main(int argc, char **argv)
{
   static char fallback_prog[] = "api-fs-local";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   test_operand_rules();
   test_errno_mapping();
   test_confined_dir_walk();
   return 0;
}
