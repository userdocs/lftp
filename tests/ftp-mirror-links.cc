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
// stepped here meanwhile; the SFTP mock is this program run as ssh.
// lftp-mirror-links does the same over FISH.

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
static char self_path[PATH_MAX];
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

#define SETTINGS "set net:max-retries 1; set net:timeout 30; set cache:enable no; " \
                 "set ftp:use-fxp no; set xfer:log no; "

// Runs lftp with these commands and steps the servers meanwhile; true when it
// succeeded. Its standard error is in "err".
static bool run_lftp(const char *cmd_text, MockFtpServer *ftp = 0, MockFtpServer *ftp2 = 0,
                     MockHttpServer *http = 0)
{
   xstring cmd;
   cmd.set(cmd_text);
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
      if(ftp)
         ftp->Step();
      if(ftp2)
         ftp2->Step();
      if(http)
         http->Step();
      usleep(1000);
   }
   CHECK(WIFEXITED(status) && WEXITSTATUS(status) < 126);
   return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// Runs "mirror <args>" from the login directory of the server.
static bool mirror(Server &srv, const char *args)
{
   xstring cmd;
   cmd.vset(SETTINGS "open ", srv.Url(), "; mirror ", args, NULL);
   return run_lftp(cmd, &srv.ftp);
}

static void check_no_error()
{
   xstring err;
   read_file("err", err);
   CHECK(err.length() == 0);
   if(err.length() > 0)
      fprintf(stderr, "%s", err.get());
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

// Listings which give no types: an entry of the source without one is a file,
// unless the target has a directory of its name.
static void test_no_types_update(const char *flags)
{
   new_case("no-types-update", flags);
   Server src, dst;
   src.ftp.tree.AddFile(HOME_DIR "/s/f", "new data");
   dst.ftp.tree.AddFile(HOME_DIR "/t/f", "old");
   src.ftp.names_only.set(HOME_DIR "/s");
   dst.ftp.names_only.set(HOME_DIR "/t");

   xstring from, to, cmd;
   from.set(src.Url());
   to.set(dst.Url());
   cmd.vset(SETTINGS "mirror -e ", flags, " ", from.get(), "/s ", to.get(), "/t", NULL);
   CHECK(run_lftp(cmd, &src.ftp, &dst.ftp));
   CHECK(dst.Holds(HOME_DIR "/t/f", "new data"));
   check_no_error();
}

// -L: a link to a file has no type in the listing of either side. It replaces a
// link of the target; nothing is entered. (The mock reads a link as its text.)
static void test_followed_file_links(const char *flags)
{
   new_case("followed-file-links", flags);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/real", "data");
   srv.ftp.tree.AddLink(HOME_DIR "/s/f", "real");
   srv.ftp.tree.AddLink(HOME_DIR "/t/f", OUTSIDE "/keep");

   xstring args;
   args.vset("-e -L ", flags, " ", srv.Url(), "/s ", srv.Url(), "/t", NULL);
   CHECK(mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/f"));
   CHECK(!srv.IsLink(HOME_DIR "/t/f"));
   CHECK(srv.Holds(HOME_DIR "/t/real", "data"));
   check_no_error();
}

// --recursion=missing does not enter a directory which the target shows as one,
// also when that is a followed link: nothing to report.
static void test_missing_local(const char *flags)
{
   new_case("missing-local", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/new", "new");
   make_dir("t");
   make_dir("outside");
   make_file("outside/extra", "extra");
   CHECK(symlink("../outside", in_work("t/d")) == 0);

   xstring cmd;
   cmd.vset(SETTINGS "mirror -e -L --recursion=missing ", flags, " file:", work_dir.get(), "/src ",
            work_dir.get(), "/t", NULL);
   CHECK(run_lftp(cmd));
   CHECK(exists("outside/extra"));
   CHECK(!exists("outside/new"));
   check_no_error();
}

// The source tells no types; with -L the target's link counts as a directory,
// so that "d" of the source would be entered as one.
static void test_no_types_local(const char *flags)
{
   new_case("no-types-local", flags);
   Server srv;
   srv.ftp.tree.AddDir(HOME_DIR "/s");
   srv.ftp.tree.AddDir(HOME_DIR "/s/d");
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/new", "new");
   srv.ftp.names_only.set(HOME_DIR "/s");
   make_dir("t");
   make_dir("outside");
   make_file("outside/extra", "extra");
   CHECK(symlink("../outside", in_work("t/d")) == 0);

   xstring args;
   args.vset("-e -L ", flags, " s ", work_dir.get(), "/t", NULL);
   CHECK(!mirror(srv, args));
   CHECK(exists("outside/extra"));
   CHECK(!exists("outside/new"));
   check_named("d");
}

// FTP through an HTTP proxy: the proxy's listing shows links.
static void test_ftp_proxy(const char *flags)
{
   new_case("ftp-proxy", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/new", "new");
   MockHttpServer http;
   http.tree.AddDir("/t");
   http.tree.AddDir("/outside");
   http.tree.AddFile("/outside/extra", "extra");
   http.tree.AddLink("/t/d", "../outside");

   xstring cmd;
   cmd.setf(SETTINGS "set ftp:proxy http://127.0.0.1:%d; mirror -R -e %s src ftp://host/t", http.Port(), flags);
   CHECK(!run_lftp(cmd, 0, 0, &http));
   CHECK(http.tree.Has("/outside/extra"));
   CHECK(!http.tree.Has("/outside/new"));
   CHECK(http.Count("/t/d/") == 0);
   if(http.Count("/t/d/") != 0)
      fprintf(stderr, "%s", http.log.get());
   check_named("d");
}

// The listing shows the link as one: --recursion=missing does not count it as
// an existing directory and would enter it.
static void test_missing_link(const char *flags)
{
   new_case("missing-link", flags);
   make_source("d");
   Server srv;
   make_target(srv, "d");

   xstring args;
   args.vset("-R -e --recursion=missing ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.IsLink(HOME_DIR "/t/d"));
   check_named("d");
   check_rest(srv);
}

// An HTTP listing shows no links: the target is listed once, also with -L.
static void test_http_listed_once(const char *flags)
{
   new_case("http-listed-once", flags);
   make_dir("src");
   make_dir("src/d");
   MockHttpServer http;
   http.tree.AddDir("/t/d");

   xstring cmd;
   cmd.setf(SETTINGS "mirror -R -e %s src http://127.0.0.1:%d/t", flags, http.Port());
   CHECK(run_lftp(cmd, 0, 0, &http));
   const int count = http.Count("GET /t/ HTTP");
   CHECK(count == 1);
   if(count != 1)
      fprintf(stderr, "%s", http.log.get());
   check_no_error();
}

// Runs "mirror -R -e" from src, which has an empty directory "dl", onto "tree"
// of the SFTP mock, where "dl" is a link to "../keep". The requests of all the
// connections are in `log`.
static bool mirror_sftp(const char *flags, xstring &log)
{
   make_dir("src");
   make_dir("src/dl");
   xstring log_path, cmd;
   log_path.set(in_work("sftp.log"));
   cmd.vset(SETTINGS "set sftp:connect-program \"'", self_path, "' --mock-sftp 'tree,", log_path.get(),
            "'\"; open sftp://test:pw@mock; mirror -R -e ", flags, " src tree", NULL);
   const bool ok = run_lftp(cmd);
   read_file("sftp.log", log);
   // the mirror has run
   CHECK(strstr(log, "REMOVE /home/test/tree/f1\n") != 0 || strstr(log, "REMOVE tree/f1\n") != 0);
   return ok;
}

// No request changes "keep", or "dl" and what is below it.
static void check_behind_link(const xstring &log)
{
   static const char *const changes[] = { "REMOVE ", "RMDIR ", "SETSTAT ", "MKDIR ", "RENAME ", "SYMLINK ",
                                          "OPEN " };
   xstring rest;
   rest.set(log);
   bool clean = true;
   for(const char *line = strtok(rest.get_non_const(), "\n"); line; line = strtok(0, "\n")) {
      for(size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
         if(strncmp(line, changes[i], strlen(changes[i])))
            continue;
         const size_t n = strlen(line);
         if(strstr(line, "keep") || strstr(line, "dl/") || (n >= 2 && !strcmp(line + n - 2, "dl")))
            clean = false;
      }
   }
   CHECK(clean);
   if(!clean)
      fprintf(stderr, "%s", log.get());
}

static void test_sftp(const char *flags)
{
   new_case("sftp", flags);
   xstring log;
   CHECK(!mirror_sftp(flags, log));
   check_behind_link(log);
   check_named("dl");
}

// -L: SFTP shows the followed link as a directory, which --recursion=missing
// does not enter.
static void test_sftp_missing(const char *flags)
{
   new_case("sftp-missing", flags);
   xstring args, log;
   args.vset("-L --recursion=missing ", flags, NULL);
   CHECK(mirror_sftp(args, log));
   check_behind_link(log);
   check_no_error();
}

// --- "rm -r" and "chmod -R" do not act on a doubtful entry of a listing ---
// lftp-listing-guards does the same over FISH, and there also asks the server
// about links.

static bool command(Server &srv, const char *cmd_text)
{
   xstring cmd;
   cmd.vset(SETTINGS "open ", srv.Url(), "; ", cmd_text, NULL);
   return run_lftp(cmd, &srv.ftp);
}

static void check_err(const char *want)
{
   xstring err;
   read_file("err", err);
   CHECK(err.eq(want));
   if(!err.eq(want))
      fprintf(stderr, "%s", err.get());
}

#define IN_DOUBT ": skipped, the listing leaves what it is in doubt\n"
#define KEPT ": directory not removed, it holds a skipped entry\n"

// The listing of "t" has a second line for the link "x" to "outside", which
// says that it is a directory: the name of the file "0" holds a line break.
// The first form is a plain forged line. In the second the link's own line is
// split too (its target starts with a line break) and the link is not listed
// again.
static void add_forged(Server &srv, bool split)
{
   srv.ftp.tree.AddFile(HOME_DIR "/t/keep", "keep");
   // what the forged lines leave of the name
   srv.ftp.tree.AddFile(HOME_DIR "/t/0", "0")->hidden = true;
   if(split) {
      srv.ftp.tree.AddRaw(HOME_DIR "/t", "0\r\nlrwxrwxrwx   1 owner group 1 Jan  1  2020 x -> \r\n"
                                          "drwxr-xr-x   1 owner group 4096 Jan  1  2020 x");
      srv.ftp.tree.AddLink(HOME_DIR "/t/x", OUTSIDE)->hidden = true;
   } else {
      srv.ftp.tree.AddRaw(HOME_DIR "/t", "0\r\ndrwxr-xr-x   1 owner group 4096 Jan  1  2020 x");
      srv.ftp.tree.AddLink(HOME_DIR "/t/x", OUTSIDE);
   }
}

static void test_rm_forged(const char *cmd, bool split)
{
   new_case(split ? "rm-split" : "rm-forged", cmd);
   Server srv;
   add_forged(srv, split);
   CHECK(!command(srv, cmd));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/x"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/keep"));
   xstring err;
   read_file("err", err);
   CHECK(strstr(err, "rm: t/x" IN_DOUBT) != 0);
}

static void test_chmod_forged(bool split)
{
   new_case(split ? "chmod-split" : "chmod-forged", "");
   Server srv;
   add_forged(srv, split);
   CHECK(!command(srv, "chmod -R 700 t"));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Find(HOME_DIR "/t/keep")->mode == 0700);
   CHECK(srv.ftp.tree.Find(HOME_DIR "/t/x")->mode == 0777);
   xstring err;
   read_file("err", err);
   CHECK(strstr(err, "chmod: t/x" IN_DOUBT) != 0);
}

// The link "a -> b" is read as a link "a": the forged directory line is then the
// only one of its name.
static void test_rm_arrow_name()
{
   new_case("rm-arrow-name", "");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/keep", "keep");
   srv.ftp.tree.AddFile(HOME_DIR "/t/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/t", "0\r\ndrwxr-xr-x   1 owner group 4096 Jan  1  2020 a -> b");
   srv.ftp.tree.AddLink(HOME_DIR "/t/a -> b", OUTSIDE);
   CHECK(!command(srv, "rm -r t"));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/a -> b"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/keep"));
   // the link is listed as "a", which is not there to remove
   check_err("rm: Access failed: 550 cannot delete\n" "rm: t/a -> b" IN_DOUBT "rm: t" KEPT);
}

// A server's chmod follows a link, and a name with a leading space can lose it
// on the way: a plain file with such a name is not changed by "chmod -R".
static void test_chmod_leading_space()
{
   new_case("chmod-leading-space", "");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/ f", "f");
   srv.ftp.tree.AddFile(HOME_DIR "/t/g", "g");
   CHECK(!command(srv, "chmod -R 700 t"));
   CHECK(srv.ftp.tree.Find(HOME_DIR "/t/ f")->mode == 0644);
   CHECK(srv.ftp.tree.Find(HOME_DIR "/t/g")->mode == 0700);
   check_err("chmod: t/ f" IN_DOUBT);
}

// A link which the listing shows: "chmod -R" leaves it and what it points to
// alone and "rm -r" removes it, with nothing to report.
static void test_honest_link()
{
   new_case("honest-link", "");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/d/f", "f");
   srv.ftp.tree.AddLink(HOME_DIR "/t/d/x", OUTSIDE);
   CHECK(command(srv, "chmod -R 700 t"));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Find(HOME_DIR "/t/d/f")->mode == 0700);
   CHECK(srv.ftp.tree.Find(HOME_DIR "/t/d/x")->mode == 0777);
   check_no_error();
   CHECK(command(srv, "rm -r t"));
   srv.CheckUntouched();
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t"));
   check_no_error();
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

int main(int argc, char **argv)
{
   if(argc >= 3 && !strcmp(argv[1], "--mock-sftp"))
      return mock_sftp_main(argv[2]);
   if(argc < 1 || !realpath(argv[0], self_path)) {
      perror("realpath");
      return 1;
   }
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
   test_no_types_update("");
   test_no_types_update("--depth-first");
   test_followed_file_links("");
   test_followed_file_links("--depth-first");
   test_missing_local("");
   test_missing_link("");
   test_no_types_local("");
   test_ftp_proxy("");
   test_ftp_proxy("--depth-first");
   test_http_listed_once("-L");
   test_sftp("");
   test_sftp("-x ^dl$");
   test_sftp("--depth-first");
   test_sftp_missing("");
   test_rm_forged("rm -r t", false);
   test_rm_forged("rm -rf t", false);
   test_rm_forged("glob -a rm -r t/*", false);
   test_rm_forged("rm -r t", true);
   test_chmod_forged(false);
   test_chmod_forged(true);
   test_rm_arrow_name();
   test_chmod_leading_space();
   test_honest_link();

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
