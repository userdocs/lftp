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

// "mirror -e" deletes what the source does not have. A directory of the source
// may meet a symbolic link of the same name on the target, and the server
// follows it on CWD: with -e the directory is skipped with an error, without -e
// the link is followed. lftp runs as a child against the FTP mock, which is
// stepped here meanwhile. lftp-mirror-links does the same over FISH.

#include <config.h>
#include <limits.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/wait.h>
#include "api-mock-ftp.h"

static int failures;
static xstring case_name;

#define CHECK(cond) \
   do { \
      if(!(cond)) { \
         fprintf(stderr, "FAIL %s: line %d: %s\n", case_name.get(), __LINE__, #cond); \
         failures++; \
      } \
   } while(0)

static char lftp_path[PATH_MAX];
static xstring top_dir;    // every case has a directory of its own below it
static xstring work_dir;   // the current directory of lftp
static int case_number;

static double now()
{
   struct timeval tv;
   gettimeofday(&tv, 0);
   return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6;
}

static const char *in_work(const char *name)
{
   return xstring::format("%s/%s", work_dir.get(), name);
}

static void make_dir(const char *path)
{
   CHECK(mkdir(in_work(path), 0755) == 0);
}

static void make_file(const char *path, const char *content)
{
   FILE *f = fopen(in_work(path), "w");
   CHECK(f != 0);
   if(f) {
      fputs(content, f);
      fclose(f);
   }
}

static bool exists(const char *path)
{
   struct stat st;
   return lstat(in_work(path), &st) == 0;
}

static void read_file(const char *path, xstring &out)
{
   out.set("");
   FILE *f = fopen(in_work(path), "r");
   if(!f)
      return;
   char buf[4096];
   size_t n;
   while((n = fread(buf, 1, sizeof(buf), f)) > 0)
      out.append(buf, n);
   fclose(f);
}

static void new_case(const char *name, const char *flags)
{
   case_name.vset(name, " ", flags, NULL);
   work_dir.setf("%s/%d", top_dir.get(), ++case_number);
   CHECK(mkdir(work_dir, 0755) == 0);
}

// Every entry below `dir` with its kind, mode and content.
static void snapshot(const MockTree &tree, const char *dir, xstring &out)
{
   xarray<MockNode *> kids;
   tree.Children(dir, kids);
   for(int i = 0; i < kids.count(); i++) {
      xstring path;
      path.vset(dir, "/", kids[i]->name.get(), NULL);
      out.appendf("%s %d %o %s\n", path.get(), static_cast<int>(kids[i]->kind), kids[i]->mode,
                  kids[i]->content.get() ? kids[i]->content.get() : "");
      if(kids[i]->IsDir())
         snapshot(tree, path, out);
   }
}

#define HOME_DIR "/srv/ftp"
#define OUTSIDE HOME_DIR "/outside"

// The server of one case: the target "t" of the mirror and a tree "outside".
struct Server {
   MockFtpServer ftp;
   xstring before;

   Server()
   {
      ftp.allow_stor = true;
      ftp.tree.AddFile(OUTSIDE "/keep", "outside keep");
      ftp.tree.AddFile(OUTSIDE "/extra", "outside extra");
      ftp.tree.AddFile(OUTSIDE "/sub/inner", "outside inner");
      ftp.tree.AddDir(HOME_DIR "/t");
      before.set("");
      snapshot(ftp.tree, OUTSIDE, before);
   }
   void CheckUntouched()
   {
      xstring after;
      after.set("");
      snapshot(ftp.tree, OUTSIDE, after);
      CHECK(after.eq(before));
      if(!after.eq(before))
         fprintf(stderr, "--- before\n%s--- after\n%s", before.get(), after.get());
   }
   bool IsLink(const char *path) const
   {
      const MockNode *n = ftp.tree.Find(path);
      return n && n->kind == MockNode::LINK_NODE;
   }
   bool Holds(const char *path, const char *content) const
   {
      const MockNode *n = ftp.tree.Find(path);
      return n && n->kind == MockNode::FILE_NODE && n->content.eq(content);
   }
   const char *Url() const { return xstring::format("ftp://127.0.0.1:%d", ftp.Port()); }
};

// Runs "mirror <args>" from the login directory; true when mirror succeeded.
// Its standard error is in "err".
static bool mirror(Server &srv, const char *args)
{
   xstring cmd;
   cmd.vset("set net:max-retries 1; set net:timeout 30; set cache:enable no; set ftp:use-fxp no; "
            "set xfer:log no; open ", srv.Url(), "; mirror ", args, NULL);
   const pid_t pid = fork();
   CHECK(pid >= 0);
   if(pid == 0) {
      if(chdir(work_dir) != 0)
         _exit(126);
      int in = open("/dev/null", O_RDONLY);
      dup2(in, 0);
      dup2(open("out", O_WRONLY | O_CREAT | O_TRUNC, 0644), 1);
      dup2(open("err", O_WRONLY | O_CREAT | O_TRUNC, 0644), 2);
      for(int fd = 3; fd < 1024; fd++)   // the sockets of the server
         close(fd);
      execl(lftp_path, "lftp", "-c", cmd.get(), static_cast<const char *>(0));
      _exit(127);
   }
   const double deadline = now() + 60;   // a sanitizer build is slow
   int status = -1;
   while(waitpid(pid, &status, WNOHANG) != pid) {
      if(now() >= deadline) {
         kill(pid, SIGKILL);
         waitpid(pid, &status, 0);
         CHECK(!"lftp did not end");
         break;
      }
      srv.ftp.Step();
      usleep(1000);
   }
   CHECK(WIFEXITED(status) && WEXITSTATUS(status) < 126);
   return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// One error line, and no other, names the skipped directory.
static void check_named(const char *name)
{
   xstring err, want;
   read_file("err", err);
   want.vset("mirror: ", name, ": directory skipped, the target is a symbolic link\n", NULL);
   CHECK(err.eq(want));
   if(!err.eq(want))
      fprintf(stderr, "%s", err.get());
}

// src/<dir> with a file and a directory, and more for the rest to do.
static void make_source(const char *dir)
{
   make_dir("src");
   if(strchr(dir, '/'))
      make_dir("src/a");
   make_dir(xstring::format("src/%s", dir));
   make_dir(xstring::format("src/%s/sub", dir));
   make_file(xstring::format("src/%s/new", dir), "new");
   make_file(xstring::format("src/%s/keep", dir), "source keep");
   make_file(xstring::format("src/%s/sub/deep", dir), "deep");
   make_dir("src/other");
   make_file("src/other/file", "other");
   make_file("src/top", "top");
}

// <dir> of the target is a link to "outside"; "stale" is to be removed.
static void make_target(Server &srv, const char *dir)
{
   srv.ftp.tree.AddLink(xstring::format(HOME_DIR "/t/%s", dir), OUTSIDE);
   srv.ftp.tree.AddFile(HOME_DIR "/t/stale", "stale");
}

static void check_rest(Server &srv)
{
   CHECK(srv.Holds(HOME_DIR "/t/top", "top"));
   CHECK(srv.Holds(HOME_DIR "/t/other/file", "other"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/stale"));
}

// mirror -R -e: <dir> of the source meets a link on the target.
static void test_reverse(const char *name, const char *dir, const char *flags)
{
   new_case(name, flags);
   make_source(dir);
   Server srv;
   make_target(srv, dir);

   xstring args;
   args.vset("-R -e ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.IsLink(xstring::format(HOME_DIR "/t/%s", dir)));
   check_named(dir);
   check_rest(srv);
   if(strstr(flags, "--Remove-source-files")) {
      CHECK(exists("src/d/new") && exists("src/d/keep") && exists("src/d/sub/deep"));
      CHECK(!exists("src/other/file"));
   }
}

// The source is on the server too.
static void test_server_to_server(const char *flags)
{
   new_case("server-to-server", flags);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/new", "new");
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/sub/deep", "deep");
   srv.ftp.tree.AddFile(HOME_DIR "/s/other/file", "other");
   srv.ftp.tree.AddFile(HOME_DIR "/s/top", "top");
   make_target(srv, "d");

   xstring args;
   args.vset("-e ", flags, " ", srv.Url(), "/s ", srv.Url(), "/t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.IsLink(HOME_DIR "/t/d"));
   check_named("d");
   check_rest(srv);
}

static void test_without_delete(const char *flags)
{
   new_case("without-e", flags);
   make_source("d");
   Server srv;
   make_target(srv, "d");

   xstring args;
   args.vset("-R ", flags, " src t", NULL);
   CHECK(mirror(srv, args));
   CHECK(srv.IsLink(HOME_DIR "/t/d"));
   CHECK(srv.Holds(OUTSIDE "/new", "new"));
   CHECK(srv.Holds(OUTSIDE "/sub/deep", "deep"));
   CHECK(srv.Holds(OUTSIDE "/extra", "outside extra"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/stale"));
}

// The top directory, which the user names, may be a link.
static void test_linked_top(const char *flags)
{
   new_case("linked-top", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/new", "new");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/real/stale", "stale");
   srv.ftp.tree.AddFile(HOME_DIR "/real/d/stale", "stale");
   srv.ftp.tree.AddLink(HOME_DIR "/top", HOME_DIR "/real");

   xstring args;
   args.vset("-R -e ", flags, " src top", NULL);
   CHECK(mirror(srv, args));
   CHECK(srv.Holds(HOME_DIR "/real/d/new", "new"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/real/stale"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/real/d/stale"));
}

// A listing of the target which gives no types: a directory cannot be told from
// a link there, so none which the target has is entered.
static void test_no_types(const char *flags)
{
   new_case("no-types", flags);
   make_source("d");
   Server srv;
   make_target(srv, "d");
   srv.ftp.tree.AddDir(HOME_DIR "/t/other");
   srv.ftp.names_only.set(HOME_DIR "/t");

   xstring args;
   args.vset("-R -e ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.IsLink(HOME_DIR "/t/d"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/other/file"));
   CHECK(srv.Holds(HOME_DIR "/t/top", "top"));

   xstring err;
   read_file("err", err);
   CHECK(strstr(err, "mirror: d: directory skipped, the type of the target is unknown\n") != 0);
   CHECK(strstr(err, "mirror: other: directory skipped, the type of the target is unknown\n") != 0);
}

// A source file over a link, and a link which the source does not have: the
// link is removed, never what it points to.
static void test_link_removed(const char *flags)
{
   new_case("link-removed", flags);
   make_dir("src");
   make_file("src/file", "data");
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/t/file", OUTSIDE);
   srv.ftp.tree.AddLink(HOME_DIR "/t/gone", OUTSIDE);

   xstring args;
   args.vset("-R -e ", flags, " src t", NULL);
   CHECK(mirror(srv, args));
   srv.CheckUntouched();
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/gone"));
   CHECK(srv.Holds(HOME_DIR "/t/file", "data"));
}

// The directories of LFTP_MODULE_PATH, absolute: lftp runs in other ones.
static void absolute_module_path()
{
   const char *path = getenv("LFTP_MODULE_PATH");
   if(!path)
      return;
   xstring rest, result;
   rest.set(path);
   result.set("");
   for(const char *dir = strtok(rest.get_non_const(), ":"); dir; dir = strtok(0, ":")) {
      char full[PATH_MAX];
      if(!realpath(dir, full))
         continue;
      if(result.length() > 0)
         result.append(':');
      result.append(full);
   }
   setenv("LFTP_MODULE_PATH", result, 1);
}

int main()
{
   if(!realpath("../src/lftp", lftp_path)) {
      fprintf(stderr, "no lftp binary: ../src/lftp\n");
      return 1;
   }
   absolute_module_path();
   signal(SIGPIPE, SIG_IGN);

   char dir[] = "/tmp/ftp-mirror-links.XXXXXX";
   if(!mkdtemp(dir)) {
      perror("mkdtemp");
      return 1;
   }
   top_dir.set(dir);
   setenv("HOME", dir, 1);
   setenv("LC_ALL", "C", 1);
   const char *const unset[] = { "LFTP_HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME",
                                 "http_proxy", "ftp_proxy", "no_proxy" };
   for(size_t i = 0; i < sizeof(unset) / sizeof(unset[0]); i++)
      unsetenv(unset[i]);

   // "-x ^d$" matches the link, but not the directory "d/" of the source.
   const char *const reverse[] = { "", "--delete-first", "--depth-first", "--no-empty-dirs", "--scan-all-first",
      "--overwrite", "--Remove-source-files", "-L", "-L --depth-first", "-L --scan-all-first", "-x ^d$",
      "-x ^d$ --depth-first", "-x ^d$ --delete-excluded" };
   for(size_t i = 0; i < sizeof(reverse) / sizeof(reverse[0]); i++)
      test_reverse("reverse", "d", reverse[i]);
   const char *const some[] = { "", "--depth-first", "--scan-all-first" };
   for(size_t i = 0; i < sizeof(some) / sizeof(some[0]); i++) {
      test_reverse("nested", "a/d", some[i]);
      test_server_to_server(some[i]);
      test_without_delete(some[i]);
      test_linked_top(some[i]);
      test_link_removed(some[i]);
   }
   test_no_types("");
   test_no_types("--depth-first");
   test_linked_top("-L");
   test_link_removed("-L");
   test_link_removed("--delete-first");

   const pid_t rm = fork();
   if(rm == 0) {
      execlp("rm", "rm", "-rf", dir, static_cast<char *>(0));
      _exit(127);
   }
   if(rm > 0)
      waitpid(rm, 0, 0);
   printf("%d cases\n", case_number);
   return failures ? 1 : 0;
}
