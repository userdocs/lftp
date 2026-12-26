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
#include "private-home.h"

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
static int run_limit = 60;   // seconds which one lftp may take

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

#define PARTIAL_LINE ": the listing has lines which were not understood, nothing is removed and no mode is changed there\n"
#define HOME_DIR "/srv/ftp"
#define OUTSIDE HOME_DIR "/outside"

// The server of one case: the target "t" of the mirror and a tree "outside".
struct Server {
   MockFtpServer ftp;
   xstring before;

   Server()
   {
      ftp.allow_stor = true;
      ftp.chmod_follows = true;
      ftp.follow_parents = true;
      ftp.tree.AddFile(OUTSIDE "/keep", "outside keep");
      ftp.tree.AddFile(OUTSIDE "/extra", "outside extra");
      ftp.tree.AddFile(OUTSIDE "/sub/inner", "outside inner");
      ftp.tree.AddDir(HOME_DIR "/t");
      TakeSnapshot();
   }
   // what "outside" holds now is what it has to hold at the end
   void TakeSnapshot()
   {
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
   const double deadline = now() + run_limit;   // a sanitizer build is slow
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

static void check_err(const char *want);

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
// unless the target has a directory of its name. No line of them is understood,
// so -e removes nothing.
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
   CHECK(!run_lftp(cmd, &src.ftp, &dst.ftp));
   CHECK(dst.Holds(HOME_DIR "/t/f", "new data"));
   check_err("mirror: ." PARTIAL_LINE);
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
   check_err("mirror: ." PARTIAL_LINE "mirror: d: directory skipped, the target is a symbolic link\n");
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

// get -E: the download stands, and a source which the server does not remove is
// an error. A 550 may say "permission denied": the file counts as kept.
static void test_get_E_refused()
{
   new_case("get-E-refused", "");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/a", "data");
   srv.ftp.deny_dele = true;
   CHECK(!command(srv, "get -E t/a -o a"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/a"));
   xstring err;
   read_file("err", err);
   CHECK(strstr(err, "could not remove the source: Access failed: 550 cannot delete") != 0);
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

// --- "mirror" does not act on a doubtful entry, nor change a mode through a link ---

#define SKIPPED ": skipped, the listing leaves what it is in doubt\n"
#define NOT_CHANGED ": mode not changed, the listing leaves what it is in doubt\n"

static unsigned mode_of(const Server &srv, const char *path)
{
   const MockNode *n = srv.ftp.tree.Find(path);
   return n ? n->mode : 0;
}

// A local file in the source of an upload, with this mode.
static void make_mode_file(const char *path, const char *content, unsigned mode)
{
   make_file(path, content);
   CHECK(chmod(in_work(path), mode) == 0);
}

// What is said of add_forged(): the split link line is in doubt under both names.
static void check_forged_names(bool split)
{
   check_err(split ? "mirror: x" SKIPPED "mirror: x -> " SKIPPED : "mirror: x" SKIPPED);
}

// -e onto a target with a forged directory line over a link: from a local tree
// ("-R") or from the server. The source has no "x", which -e would remove, or
// has one, which mirror would enter.
static void test_mirror_forged_target(const char *flags, bool upload, bool has_x, bool split)
{
   new_case(upload ? (has_x ? "mirror-up-x" : "mirror-up") : (has_x ? "mirror-copy-x" : "mirror-copy"), flags);
   Server srv;
   add_forged(srv, split);
   srv.ftp.tree.AddFile(HOME_DIR "/t/stale", "stale");
   xstring args;
   if(upload) {
      make_dir("src");
      make_file("src/new", "new");
      if(has_x) {
         make_dir("src/x");
         make_file("src/x/new", "new in x");
      }
      args.vset("-R -e ", flags, " src t", NULL);
   } else {
      srv.ftp.tree.AddFile(HOME_DIR "/s/new", "new");
      if(has_x)
         srv.ftp.tree.AddFile(HOME_DIR "/s/x/new", "new in x");
      args.vset("-e ", flags, " ", srv.Url(), "/s ", srv.Url(), "/t", NULL);
   }
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/x"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/stale"));
   CHECK(srv.Holds(HOME_DIR "/t/new", "new"));
   check_forged_names(split);
}

// The forged directory is in the source: --Remove-source-files removes nothing
// behind the link, and -e keeps what the target has under the skipped name.
static void test_mirror_forged_source(const char *flags, bool split)
{
   new_case("mirror-source", flags);
   Server srv;
   add_forged(srv, split);
   make_dir("got");
   make_dir("got/x");
   make_file("got/x/mine", "mine");
   make_file("got/stale", "stale");

   xstring args;
   args.vset(flags, " t got", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/x"));
   CHECK(exists("got/keep"));
   CHECK(!exists("got/x/keep"));
   CHECK(exists("got/x/mine"));
   CHECK(exists("got/stale") == (strstr(flags, "-e") == 0));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/keep") == (strstr(flags, "--Remove-source-files") == 0));
   check_forged_names(split);
}

// The link "a -> b" is listed as a link "a", and the link " d" is not shown, as
// when a listing loses its leading space: a directory of the source with such a
// name, which the target does not show, is left alone.
static void test_mirror_other_name(const char *flags)
{
   new_case("mirror-other-name", flags);
   make_dir("src");
   make_dir("src/a -> b");
   make_file("src/a -> b/new", "new");
   make_dir("src/ d");
   make_file("src/ d/new", "new");
   make_file("src/top", "top");
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/t/a -> b", OUTSIDE);
   srv.ftp.tree.AddLink(HOME_DIR "/t/ d", OUTSIDE)->hidden = true;

   xstring args;
   args.vset("-R -e ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.IsLink(HOME_DIR "/t/a -> b"));
   CHECK(srv.Holds(HOME_DIR "/t/top", "top"));
   xstring err;
   read_file("err", err);
   CHECK(strstr(err, "mirror: a -> b" SKIPPED) != 0);
   CHECK(strstr(err, "mirror:  d" SKIPPED) != 0);
}

// A server's chmod follows a link. A source file over a link to a directory,
// which is not removed, fails to upload, and its mode is not set.
static void test_chmod_dir_link(const char *flags, bool deny_dele)
{
   new_case(deny_dele ? "chmod-kept-dir-link" : "chmod-dir-link", flags);
   make_dir("src");
   make_mode_file("src/x", "data", 0600);
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/t/x", OUTSIDE);
   srv.ftp.deny_dele = deny_dele;
   xstring args;
   args.vset("-R ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(mode_of(srv, OUTSIDE) == 0755);
}

// A link to a file is written through, when it is overwritten or the server
// does not remove it: the mode of what it points to stays.
static void test_chmod_file_link(const char *flags, bool deny_dele)
{
   new_case(deny_dele ? "chmod-kept-link" : "chmod-overwritten-link", flags);
   make_dir("src");
   make_mode_file("src/f", "data", 0600);
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/t/f", OUTSIDE "/keep");
   srv.ftp.deny_dele = deny_dele;
   xstring args;
   args.vset("-R ", flags, " src t", NULL);
   CHECK(mirror(srv, args));
   CHECK(mode_of(srv, OUTSIDE "/keep") == 0644);
}

// A link which the transfer replaces gets the mode of the source.
static void test_chmod_replaced_link(const char *flags)
{
   new_case("chmod-replaced-link", flags);
   make_dir("src");
   make_mode_file("src/f", "data", 0600);
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/t/f", OUTSIDE "/keep");
   xstring args;
   args.vset("-R ", flags, " src t", NULL);
   CHECK(mirror(srv, args));
   srv.CheckUntouched();
   CHECK(!srv.IsLink(HOME_DIR "/t/f"));
   CHECK(mode_of(srv, HOME_DIR "/t/f") == 0600);
   check_no_error();
}

// Without -e a source directory goes into a link to a directory, whose mode
// stays.
static void test_chmod_followed_dir(const char *flags)
{
   new_case("chmod-followed-dir", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/new", "new");
   CHECK(chmod(in_work("src/d"), 0750) == 0);
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/t/d", OUTSIDE);
   xstring args;
   args.vset("-R ", flags, " src t", NULL);
   CHECK(mirror(srv, args));
   CHECK(srv.Holds(OUTSIDE "/new", "new"));
   CHECK(mode_of(srv, OUTSIDE) == 0755);
   check_no_error();
}

// A leading space can be lost on the way: no mode is set for such a name.
static void test_mirror_leading_space()
{
   new_case("mirror-leading-space", "");
   make_dir("src");
   make_mode_file("src/ f", "f", 0600);
   make_mode_file("src/g", "g", 0600);
   Server srv;
   CHECK(!mirror(srv, "-R src t"));
   CHECK(srv.Holds(HOME_DIR "/t/ f", "f"));
   CHECK(mode_of(srv, HOME_DIR "/t/ f") == 0644);
   CHECK(mode_of(srv, HOME_DIR "/t/g") == 0600);
   check_err("mirror:  f" NOT_CHANGED);
}

// --- a proxy which does not tell the target of a link ---

#define PROXY_SETTINGS SETTINGS "set ftp:proxy http://127.0.0.1:%d; "

static void add_bare_link(MockHttpServer &http, const char *path, const char *target)
{
   http.tree.AddLink(path, target)->no_target = true;
}

// Such a link is listed as a file or directory: -e and "rm -r" leave it alone.
static void test_proxy_bare_link(const char *flags)
{
   new_case("proxy-bare-link", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/new", "new");
   MockHttpServer http;
   http.tree.AddDir("/t");
   http.tree.AddFile("/outside/extra", "extra");
   add_bare_link(http, "/t/d", "../outside");

   xstring cmd;
   cmd.setf(PROXY_SETTINGS "mirror -R -e %s src ftp://host/t", http.Port(), flags);
   CHECK(!run_lftp(cmd, 0, 0, &http));
   CHECK(http.tree.Has("/outside/extra"));
   CHECK(!http.tree.Has("/outside/new"));
   CHECK(http.Count("/t/d/") == 0);
   check_err("mirror: d" SKIPPED);
}

static void test_proxy_bare_link_rm()
{
   new_case("proxy-bare-link-rm", "");
   MockHttpServer http;
   http.tree.AddDir("/t");
   http.tree.AddFile("/outside/extra", "extra");
   add_bare_link(http, "/t/d", "../outside");

   xstring cmd;
   cmd.setf(PROXY_SETTINGS "rm -r ftp://host/t", http.Port());
   CHECK(!run_lftp(cmd, 0, 0, &http));
   CHECK(http.tree.Has("/outside/extra"));
   CHECK(http.tree.Has("/t/d"));
   CHECK(http.Count("DELETE ") == 0);
   xstring err;
   read_file("err", err);
   CHECK(strstr(err, "/d: skipped, the listing leaves what it is in doubt\n") != 0);
}

// A plain download takes it for the file which it is listed as, and asks for
// it, as before. (The mock does not follow the link.)
static void test_proxy_bare_link_download()
{
   new_case("proxy-bare-link-download", "");
   MockHttpServer http;
   http.tree.AddDir("/t");
   http.tree.AddFile("/outside/extra", "extra");
   add_bare_link(http, "/t/f", "../outside/extra");

   xstring cmd;
   cmd.setf(PROXY_SETTINGS "mirror ftp://host/t got", http.Port());
   CHECK(!run_lftp(cmd, 0, 0, &http));
   CHECK(http.Count("GET ftp://host/t/f") > 0);
   check_err("mirror: Access failed: 404 Not Found (f)\n");
}

// --- --flat, patterns and --Remove-source-files ---

#define NOTHING_REMOVED "mirror: nothing is removed: with --flat not every name of the source is known\n"

static bool said(const char *line)
{
   xstring err;
   read_file("err", err);
   const bool found = strstr(err, line) != 0;
   if(!found)
      fprintf(stderr, "%s", err.get());
   return found;
}

// --flat puts the files side by side: what the target has for a skipped entry
// of a sub-directory is known by its base name only.
static void test_flat_skipped_source(const char *flags)
{
   new_case("flat-skipped-source", flags);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/a -> b", "odd");
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/new", "new");
   make_dir("got");
   make_file("got/a -> b", "mine");
   make_file("got/stale", "stale");

   xstring args;
   args.vset("--flat -e ", flags, " s got", NULL);
   CHECK(!mirror(srv, args));
   CHECK(exists("got/a -> b"));
   CHECK(exists("got/new"));
   CHECK(!exists("got/stale"));
   check_err("mirror: d/a -> b" SKIPPED);
}

// The names in a skipped directory are not known: nothing is removed.
static void test_flat_skipped_dir(const char *flags)
{
   new_case("flat-skipped-dir", flags);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/ d/x", "x");
   srv.ftp.tree.AddFile(HOME_DIR "/s/new", "new");
   make_dir("got");
   make_file("got/x", "mine");
   make_file("got/stale", "stale");

   xstring args;
   args.vset("--flat -e ", flags, " s got", NULL);
   CHECK(!mirror(srv, args));
   CHECK(exists("got/x"));
   CHECK(exists("got/stale"));
   CHECK(exists("got/new"));
   CHECK(said("mirror:  d" SKIPPED));
   CHECK(said(NOTHING_REMOVED));
}

// A forged line makes the link "a" of the target doubtful: nothing of that name
// is written over it, although the source file is in a sub-directory.
static void test_flat_skipped_target(const char *flags)
{
   new_case("flat-skipped-target", flags);
   make_dir("src");
   make_dir("src/d");
   make_mode_file("src/d/a", "data", 0600);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/t", "0\r\ndrwxr-xr-x   1 owner group 4096 Jan  1  2020 a");
   srv.ftp.tree.AddLink(HOME_DIR "/t/a", OUTSIDE "/keep");

   xstring args;
   args.vset("-R --flat -e ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.IsLink(HOME_DIR "/t/a"));
   CHECK(said("mirror: a" SKIPPED));
}

// A doubtful directory of a flat target has nothing to do with the source
// directory of its name: that one is mirrored, and its files are not removed.
static void test_flat_target_dir(const char *flags)
{
   new_case("flat-target-dir", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/x", "new x");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/x", "old");
   srv.ftp.tree.AddFile(HOME_DIR "/t/stale", "stale");
   srv.ftp.tree.AddFile(HOME_DIR "/t/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/t", "0\r\n-rw-r--r--   1 owner group 1 Jan  1  2020 d");
   srv.ftp.tree.AddDir(HOME_DIR "/t/d");

   xstring args;
   args.vset("-R --flat -e ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   CHECK(srv.Holds(HOME_DIR "/t/x", "new x"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/stale"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/d"));
   check_err("mirror: d" SKIPPED);
}

// The forged file "d" is left out by the patterns, and the real directory "d"
// with it: what the target has under that name stays.
static void test_excluded_source(const char *pattern, const char *flags)
{
   new_case("excluded-source", xstring::format("%s %s", pattern, flags));
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/s", "0\r\n-rw-r--r--   1 owner group 1 Jan  1  2020 d");
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/f.txt", "f");
   srv.ftp.tree.AddFile(HOME_DIR "/s/new.txt", "new");
   make_dir("got");
   make_dir("got/d");
   make_file("got/d/mine.txt", "mine");
   make_file("got/stale.txt", "stale");

   xstring args;
   args.vset("-e ", pattern, " ", flags, " s got", NULL);
   CHECK(!mirror(srv, args));
   CHECK(exists("got/d/mine.txt"));
   CHECK(exists("got/new.txt"));
   CHECK(!exists("got/stale.txt"));
   check_err("mirror: d" SKIPPED);
}

// The same one level down, where the first pass finds nothing to fetch: the
// directory is not an empty one which the target should lose.
static void test_excluded_source_below(const char *pattern)
{
   new_case("excluded-source-below", pattern);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/x/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/s/x", "0\r\n-rw-r--r--   1 owner group 1 Jan  1  2020 d");
   srv.ftp.tree.AddFile(HOME_DIR "/s/x/d/f.txt", "f");
   srv.ftp.tree.AddFile(HOME_DIR "/s/new.txt", "new");    // or the whole source counts as empty
   make_dir("got");
   make_dir("got/x");
   make_dir("got/x/d");
   make_file("got/x/d/mine.txt", "mine");

   xstring args;
   args.vset("-e --no-empty-dirs ", pattern, " s got", NULL);
   // With -i nothing in "x" is to be fetched: all of it is left alone, without a doubt to tell of.
   const bool alone = !strncmp(pattern, "-i", 2);
   CHECK(mirror(srv, args) == alone);
   CHECK(exists("got/x/d/mine.txt"));
   CHECK(exists("got/new.txt"));
   if(alone)
      check_no_error();
   else
      check_err("mirror: x/d" SKIPPED);
}

// With --flat a sub-directory that is not listed, or not entered, leaves names unknown.
static void test_flat_list_error(bool enters)
{
   new_case("flat-list-error", enters ? "LIST" : "CWD");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/new", "new");
   if(enters) {
      srv.ftp.tree.AddFile(HOME_DIR "/s/x/a", "a");
      srv.ftp.deny_path.set(HOME_DIR "/s/x");
   } else    // listed, and gone when it is entered
      srv.ftp.tree.AddRaw(HOME_DIR "/s", "0\r\ndrwxr-xr-x   2 owner group 4096 Jan  1  2020 x");
   make_dir("got");
   make_file("got/a", "a");

   CHECK(!mirror(srv, "--flat -e s got"));
   CHECK(exists("got/a"));
   CHECK(exists("got/new"));
}

// The same with --flat, where the files of "d" are not in a directory.
static void test_excluded_source_flat(const char *pattern)
{
   new_case("excluded-source-flat", pattern);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/s", "0\r\n-rw-r--r--   1 owner group 1 Jan  1  2020 d");
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/f.txt", "f");
   srv.ftp.tree.AddFile(HOME_DIR "/s/new.txt", "new");
   make_dir("got");
   make_file("got/f.txt", "mine");

   xstring args;
   args.vset("--flat -e ", pattern, " s got", NULL);
   CHECK(!mirror(srv, args));
   CHECK(exists("got/f.txt"));
   CHECK(exists("got/new.txt"));
   check_err(NOTHING_REMOVED);
}

// add_forged() with files which the patterns of these cases let through, and
// which they leave out.
static void add_forged_txt(Server &srv, bool split)
{
   add_forged(srv, split);
   srv.ftp.tree.AddFile(OUTSIDE "/o.txt", "outside txt");
   srv.ftp.tree.AddFile(HOME_DIR "/t/keep.txt", "keep");
   srv.TakeSnapshot();
}

// The line which is split is left out by the patterns: the forged directory is
// still in doubt. On the target of an upload with -e.
static void test_excluded_target(const char *pattern, const char *flags, bool split, bool has_x)
{
   new_case("excluded-target", xstring::format("%s %s", pattern, flags));
   make_dir("src");
   make_file("src/new.txt", "new");
   if(has_x) {
      make_dir("src/x");
      make_file("src/x/new.txt", "new in x");
   }
   Server srv;
   add_forged_txt(srv, split);

   xstring args;
   args.vset("-R -e ", pattern, " ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/x"));
   CHECK(srv.Holds(HOME_DIR "/t/new.txt", "new"));
   CHECK(said("mirror: x" SKIPPED));
}

// And in the source of a download.
static void test_excluded_forged_source(const char *pattern, const char *flags, bool split)
{
   new_case("excluded-forged-source", xstring::format("%s %s", pattern, flags));
   Server srv;
   add_forged_txt(srv, split);
   make_dir("got");
   make_dir("got/x");
   make_file("got/x/mine.txt", "mine");

   xstring args;
   args.vset(flags, " ", pattern, " t got", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(exists("got/keep.txt"));
   CHECK(!exists("got/x/o.txt"));
   CHECK(exists("got/x/mine.txt"));
   CHECK(said("mirror: x" SKIPPED));
}

// A forged line of the right size and a newer date must not make a source file
// look uploaded: it would be removed.
static void test_remove_source_doubtful_target(const char *flags)
{
   new_case("remove-source-target", flags);
   make_dir("src");
   make_file("src/f", "data");
   make_file("src/g", "g");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/t", "0\r\n-rw-r--r--   1 owner group 4 Jan  1  2035 f");
   srv.ftp.tree.AddLink(HOME_DIR "/t/f", OUTSIDE "/keep");

   xstring args;
   args.vset("-R --Remove-source-files ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(exists("src/f"));
   CHECK(!exists("src/g"));
   CHECK(srv.Holds(HOME_DIR "/t/g", "g"));
   check_err("mirror: f" SKIPPED);
}

// --- --Remove-source-files asks the server before it removes a file which it
// has not transferred ---

#define NOT_CONFIRMED ": source file not removed, the server does not confirm the file on the target\n"
#define OTHER_SIZE ": source file not removed, the server gives another size for the target\n"
#define LINK_KEPT ": source link not removed, the server cannot be asked where a link on the target points\n"

// A local file of 2019: older than everything on the mock server, so that the
// date does not set it apart from a file of the same size.
static void make_old_file(const char *path, const char *content)
{
   make_file(path, content);
   struct timeval tv[2] = { { 1546300800, 0 }, { 1546300800, 0 } };
   CHECK(utimes(in_work(path), tv) == 0);
}

static int count_requests(const MockFtpServer &ftp, const char *request)
{
   int n = 0;
   for(const char *p = ftp.log.get(); p && (p = strstr(p, request)) != 0; p++)
      n++;
   return n;
}

// The listing of "dir" has a line for a file "f" of 4 bytes which the server
// does not have: the name of the file "0" holds a line break.
static void add_forged_file(Server &srv, const char *dir, bool mlsd)
{
   srv.ftp.mlsd = mlsd;
   srv.ftp.tree.AddFile(xstring::cat(dir, "/0", NULL), "0")->hidden = true;
   srv.ftp.tree.AddRaw(dir, mlsd ? "0\r\ntype=file;size=4;modify=20350101000000;UNIX.mode=0644; f"
                                 : "0\r\n-rw-r--r--   1 owner group 4 Jan  1  2035 f");
}

// "f" is on the forged line alone and stays in the source. "g" is transferred,
// "h" is on the target and the server says so: both are removed.
static void test_remove_source_forged(const char *flags, bool mlsd)
{
   new_case(mlsd ? "remove-source-forged-mlsd" : "remove-source-forged", flags);
   make_dir("src");
   make_old_file("src/f", "data");
   make_old_file("src/g", "g");
   make_old_file("src/h", "here");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/h", "here");
   add_forged_file(srv, HOME_DIR "/t", mlsd);

   xstring args;
   args.vset("-R --Remove-source-files ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   CHECK(exists("src/f"));
   CHECK(!exists("src/g"));
   CHECK(!exists("src/h"));
   CHECK(srv.Holds(HOME_DIR "/t/g", "g"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/f"));
   check_err("mirror: f" NOT_CONFIRMED);
}

// The same in a subdirectory; with --flat its files are in the top of the target.
static void test_remove_source_forged_below(const char *flags, bool flat)
{
   new_case("remove-source-forged-below", flags);
   make_dir("src");
   make_dir("src/d");
   make_old_file("src/d/f", "data");
   make_old_file("src/d/h", "here");
   Server srv;
   srv.ftp.tree.AddFile(flat ? HOME_DIR "/t/h" : HOME_DIR "/t/d/h", "here");
   add_forged_file(srv, flat ? HOME_DIR "/t" : HOME_DIR "/t/d", false);

   xstring args;
   args.vset("-R --Remove-source-files ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   CHECK(exists("src/d/f"));
   CHECK(!exists("src/d/h"));
   check_err("mirror: d/f" NOT_CONFIRMED);
}

static void test_remove_source_server_to_server(const char *flags, bool mlsd)
{
   new_case(mlsd ? "remove-source-copy-mlsd" : "remove-source-copy", flags);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/f", "data");
   srv.ftp.tree.AddFile(HOME_DIR "/s/h", "here");
   srv.ftp.tree.AddFile(HOME_DIR "/t/h", "here");
   add_forged_file(srv, HOME_DIR "/t", mlsd);

   xstring args;
   args.vset(flags, " ", srv.Url(), "/s ", srv.Url(), "/t", NULL);
   CHECK(!mirror(srv, args));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/s/f"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/s/h"));
   check_err("mirror: f" NOT_CONFIRMED);
}

// With --Move the directories which hold a kept file stay, without an error of
// their own; the others are removed.
static void test_remove_source_move_dirs()
{
   new_case("remove-source-move-dirs", "");
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_old_file("src/d/f", "data");
   make_old_file("src/e/h", "here");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/e/h", "here");
   add_forged_file(srv, HOME_DIR "/t/d", false);

   CHECK(!mirror(srv, "-R --Move src t"));
   CHECK(exists("src/d/f"));
   CHECK(!exists("src/e"));
   check_err("mirror: d/f" NOT_CONFIRMED);
}

// --loop ends when all that is left in the source has been confirmed.
static void test_remove_source_loop()
{
   new_case("remove-source-loop", "--loop --parallel=3");
   make_dir("src");
   make_old_file("src/g", "g");
   make_old_file("src/h", "here");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/h", "here");

   CHECK(mirror(srv, "-R --Remove-source-files --loop --parallel=3 src t"));
   CHECK(!exists("src/g"));
   CHECK(!exists("src/h"));
   CHECK(count_requests(srv.ftp, " SIZE ") == 1);
   check_no_error();
}

// The server has an "f", of another size than the forged line says.
static void test_remove_source_other_size()
{
   new_case("remove-source-other-size", "");
   make_dir("src");
   make_old_file("src/f", "data");
   Server srv;
   add_forged_file(srv, HOME_DIR "/t", false);
   srv.ftp.tree.AddFile(HOME_DIR "/t/f", "xx")->hidden = true;

   CHECK(!mirror(srv, "-R --Remove-source-files src t"));
   CHECK(exists("src/f"));
   check_err("mirror: f" OTHER_SIZE);
}

static void test_remove_source_no_size()
{
   new_case("remove-source-no-size", "");
   make_dir("src");
   make_old_file("src/h", "here");
   make_old_file("src/i", "there");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/h", "here");
   srv.ftp.tree.AddFile(HOME_DIR "/t/i", "there");
   srv.ftp.no_size = true;

   CHECK(!mirror(srv, "-R --Remove-source-files src t"));
   CHECK(exists("src/h"));
   CHECK(exists("src/i"));
   check_err("mirror: h" NOT_CONFIRMED "mirror: i" NOT_CONFIRMED);
}

// With these flags the sizes may differ: the server is asked whether the file
// is there.
static void test_remove_source_any_size(const char *flags)
{
   new_case("remove-source-any-size", flags);
   make_dir("src");
   make_old_file("src/f", "data");
   make_old_file("src/h", "here");
   Server srv;
   add_forged_file(srv, HOME_DIR "/t", false);
   srv.ftp.tree.AddFile(HOME_DIR "/t/h", "another length");

   xstring args;
   args.vset("-R --Remove-source-files ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   CHECK(exists("src/f"));
   CHECK(!exists("src/h"));
   CHECK(srv.Holds(HOME_DIR "/t/h", "another length"));
   check_err("mirror: f" NOT_CONFIRMED);
}

// One request for each file which is on the target, an empty one too, and none
// without --Remove-source-files.
static void test_remove_source_requests(bool remove)
{
   new_case("remove-source-requests", remove ? "--Remove-source-files" : "");
   make_dir("src");
   make_old_file("src/e", "");
   make_old_file("src/h", "here");
   make_dir("src/d");
   make_old_file("src/d/i", "there");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/e", "");
   srv.ftp.tree.AddFile(HOME_DIR "/t/h", "here");
   srv.ftp.tree.AddFile(HOME_DIR "/t/d/i", "there");

   CHECK(mirror(srv, remove ? "-R --Remove-source-files src t" : "-R src t"));
   CHECK(exists("src/e") != remove);
   CHECK(exists("src/h") != remove);
   CHECK(exists("src/d/i") != remove);
   CHECK(count_requests(srv.ftp, " SIZE ") == (remove ? 3 : 0));
   CHECK(count_requests(srv.ftp, " STOR ") == 0);
   check_no_error();
}

// The script removes only what the server has confirmed.
static void test_remove_source_script()
{
   new_case("remove-source-script", "");
   make_dir("src");
   make_old_file("src/f", "data");
   make_old_file("src/h", "here");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/h", "here");
   add_forged_file(srv, HOME_DIR "/t", false);

   CHECK(!mirror(srv, "-R --Remove-source-files --script=script src t"));
   CHECK(exists("src/f"));
   CHECK(exists("src/h"));
   xstring script;
   read_file("script", script);
   CHECK(strstr(script, "/src/h\n") != 0);
   CHECK(strstr(script, "/src/f\n") == 0);
   check_err("mirror: f" NOT_CONFIRMED);
}

// A link which is on the target already: the server cannot say where it points.
static void test_remove_source_link_there()
{
   new_case("remove-source-link-there", "");
   make_dir("src");
   CHECK(symlink("elsewhere", in_work("src/l")) == 0);
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/t/l", "elsewhere");

   CHECK(!mirror(srv, "-R --Remove-source-files src t"));
   CHECK(exists("src/l"));
   check_err("mirror: l" LINK_KEPT);
}

// A link which the server refuses to make stays.
static void test_remove_source_link_failed()
{
   new_case("remove-source-link-failed", "");
   make_dir("src");
   CHECK(symlink("elsewhere", in_work("src/l")) == 0);
   make_old_file("src/g", "g");
   Server srv;
   // there, but not listed: the server refuses to make a link of that name
   srv.ftp.tree.AddFile(HOME_DIR "/t/l", "x")->hidden = true;

   CHECK(!mirror(srv, "-R --Remove-source-files src t"));
   CHECK(exists("src/l"));
   CHECK(!exists("src/g"));
   CHECK(srv.Holds(HOME_DIR "/t/l", "x"));
   CHECK(srv.ftp.Saw("SITE SYMLINK elsewhere"));
}

// An HTTP target is asked too, with HEAD or PROPFIND: one request for a file.
// A file in a subdirectory has its path for a name with --scan-all-first.
static void test_remove_source_http(bool propfind, const char *flags)
{
   new_case(propfind ? "remove-source-http-propfind" : "remove-source-http-index", flags);
   make_dir("src");
   make_dir("src/d");
   make_old_file("src/d/j", "deep");
   make_old_file("src/h", "here");
   make_old_file("src/i", "there");
   MockHttpServer http;
   if(propfind)
      http.EnablePropfind();
   http.tree.AddFile("/t/h", "here");
   http.tree.AddFile("/t/i", "there");
   http.tree.AddFile("/t/d/j", "deep");

   xstring cmd;
   cmd.setf(SETTINGS "%smirror -R --Remove-source-files %s src http://127.0.0.1:%d/t",
            propfind ? "set http:use-propfind on; " : "", flags, http.Port());
   CHECK(run_lftp(cmd, 0, 0, &http));
   CHECK(!exists("src/h"));
   CHECK(!exists("src/i"));
   CHECK(!exists("src/d/j"));
   const char *const h = propfind ? "PROPFIND /t/h " : "HEAD /t/h ";
   // the index page gives no sizes, so the listing asks for each file first
   const int count = propfind ? 1 : 2;
   CHECK(http.Count(h) == count);
   if(http.Count(h) != count)
      fprintf(stderr, "%s", http.log.get());
   check_no_error();
}

// A link which cannot be made here, its target is too long for the system.
static void test_remove_source_local_link_failed()
{
   new_case("remove-source-local-link-failed", "");
   make_dir("got");
   xstring far;
   far.set("");
   for(int i = 0; i < 5000; i++)
      far.append('a');
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/s/l", far);

   CHECK(!mirror(srv, "--Remove-source-files s got"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/s/l"));
   CHECK(!exists("got/l"));
}

// --- a listing with lines which the chosen parser rejects ---
// ftp-list-marks has the parsers alone. Here forged DOS lines outnumber the real
// lines of a directory: the DOS parser is chosen, and the real lines, the link's
// own among them, are dropped.

#define NOT_UNDERSTOOD ": directory skipped, its listing has lines which were not understood\n"

#define DOS_DIR "\r\n07-13-98  09:06PM       <DIR>          "

// `dir` holds "keep" and the link "x" to "outside". The name of the file "0"
// holds line breaks: eight DOS lines which say that "x" is a directory.
static void add_majority(Server &srv, const char *dir, bool mlsd)
{
   srv.ftp.mlsd = mlsd;
   srv.ftp.nlst_names = true;
   srv.ftp.tree.AddFile(xstring::format("%s/keep", dir), "keep");
   srv.ftp.tree.AddFile(xstring::format("%s/0", dir), "0")->hidden = true;
   xstring name;
   name.set("0");
   for(int i = 0; i < 8; i++)
      name.append(DOS_DIR "x");
   srv.ftp.tree.AddRaw(dir, name);
   srv.ftp.tree.AddLink(xstring::format("%s/x", dir), OUTSIDE);
}

// The lines were listed as the case means it: over MLSD when the server has it.
static void check_listed(const Server &srv, bool mlsd)
{
   CHECK((strstr(srv.ftp.log, " MLSD\n") != 0) == mlsd);
}

static const char *over(bool mlsd)
{
   return mlsd ? "MLSD" : "LIST";
}

static void test_rm_majority(const char *cmd, bool mlsd)
{
   new_case("rm-majority", xstring::format("%s %s", over(mlsd), cmd));
   Server srv;
   add_majority(srv, HOME_DIR "/t", mlsd);
   CHECK(!command(srv, cmd));
   check_listed(srv, mlsd);
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/x"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/keep"));
   check_err("rm: t" NOT_UNDERSTOOD);
}

static void test_chmod_majority(bool mlsd)
{
   new_case("chmod-majority", over(mlsd));
   Server srv;
   add_majority(srv, HOME_DIR "/t", mlsd);
   CHECK(!command(srv, "chmod -R 700 t"));
   srv.CheckUntouched();
   CHECK(mode_of(srv, HOME_DIR "/t") == 0700);      // the path which was named
   CHECK(mode_of(srv, HOME_DIR "/t/keep") == 0644);
   CHECK(mode_of(srv, HOME_DIR "/t/x") == 0777);
   check_err("chmod: t" NOT_UNDERSTOOD);
}

// The marked directory is below the named one: the rest is done.
static void test_rm_majority_below()
{
   new_case("rm-majority-below", "");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/top/good", "good");
   add_majority(srv, HOME_DIR "/top/t", false);
   CHECK(!command(srv, "rm -r top"));
   srv.CheckUntouched();
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/top/good"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/top/t/keep"));
   check_err("rm: top/t" NOT_UNDERSTOOD "rm: top" KEPT);
}

// -e onto such a target. "stale" is in no listing of the chosen parser; the
// names of the NLST fallback would have it removed.
static void test_mirror_majority_target(const char *flags, bool mlsd)
{
   new_case("mirror-majority-up", xstring::format("%s %s", over(mlsd), flags));
   make_dir("src");
   make_mode_file("src/new", "new", 0600);
   Server srv;
   add_majority(srv, HOME_DIR "/t", mlsd);
   srv.ftp.tree.AddFile(HOME_DIR "/t/stale", "stale");
   srv.ftp.tree.AddFile(HOME_DIR "/t/q", "excluded");

   xstring args;
   args.vset("-R -e ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   check_listed(srv, mlsd);
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/x"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/keep"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/stale"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/q"));
   CHECK(srv.Holds(HOME_DIR "/t/new", "new"));
   CHECK(mode_of(srv, HOME_DIR "/t/new") == 0644);
   check_err("mirror: ." PARTIAL_LINE);
}

// The source has a directory "x" too: mirror transfers into it, through the link,
// and deletes nothing there.
static void test_mirror_majority_entered(const char *flags, bool mlsd)
{
   new_case("mirror-majority-x", xstring::format("%s %s", over(mlsd), flags));
   make_dir("src");
   make_dir("src/x");
   make_file("src/x/new", "new in x");
   Server srv;
   add_majority(srv, HOME_DIR "/t", mlsd);

   xstring args;
   args.vset("-R -e ", flags, " src t", NULL);
   (void)mirror(srv, args);
   CHECK(srv.Holds(OUTSIDE "/keep", "outside keep"));
   CHECK(srv.Holds(OUTSIDE "/extra", "outside extra"));
   CHECK(srv.Holds(OUTSIDE "/sub/inner", "outside inner"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/keep"));
   CHECK(said("mirror: ." PARTIAL_LINE));
}

// A download: names of the source may be missing, and "x" is not what it is
// said to be. Nothing is removed on either side.
static void test_mirror_majority_source(const char *flags, bool mlsd)
{
   new_case("mirror-majority-down", xstring::format("%s %s", over(mlsd), flags));
   Server srv;
   add_majority(srv, HOME_DIR "/t", mlsd);
   make_dir("got");
   make_dir("got/x");
   make_file("got/x/mine", "mine");
   make_file("got/stale", "stale");

   xstring args;
   args.vset(flags, " t got", NULL);
   (void)mirror(srv, args);
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/x"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/keep"));
   CHECK(exists("got/keep"));
   CHECK(exists("got/x/mine"));
   CHECK(exists("got/stale"));
   CHECK(said("mirror: ." PARTIAL_LINE));
}

// The marked listing is that of a sub-directory: the rest is as ever. With
// --flat nothing is removed at the root.
static bool said_once(const char *line)
{
   xstring err;
   read_file("err", err);
   const char *found = strstr(err, "were not understood");
   const bool once = strstr(err, line) != 0 && found != 0 && strstr(found + 1, "were not understood") == 0;
   if(!once)
      fprintf(stderr, "%s", err.get());
   return once;
}

static void test_mirror_majority_below(const char *flags)
{
   new_case("mirror-majority-below", flags);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/good/g", "g");
   add_majority(srv, HOME_DIR "/s/t", false);
   make_dir("got");
   make_dir("got/good");
   make_dir("got/t");
   make_file("got/good/stale", "stale");
   make_file("got/t/mine", "mine");
   make_file("got/stale", "stale");
   const bool flat = strstr(flags, "--flat") != 0;

   xstring args;
   args.vset("-e ", flags, " s got", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(exists("got/t/mine"));
   CHECK(exists("got/stale") == flat);
   CHECK(exists("got/good/stale") == flat);
   CHECK(said_once("mirror: t" PARTIAL_LINE));
}

// The listing of the source is whole, that of a sub-directory of the target is not.
static void test_mirror_majority_target_below(const char *flags)
{
   new_case("mirror-majority-target-below", flags);
   make_dir("src");
   make_dir("src/t");
   make_file("src/t/new", "new");
   make_file("src/top", "top");
   Server srv;
   add_majority(srv, HOME_DIR "/t/t", false);
   srv.ftp.tree.AddFile(HOME_DIR "/t/t/stale", "stale");
   srv.ftp.tree.AddFile(HOME_DIR "/t/stale", "stale");

   xstring args;
   args.vset("-R -e ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/t/x"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/t/stale"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/stale"));
   CHECK(srv.Holds(HOME_DIR "/t/t/new", "new"));
   check_err("mirror: t" PARTIAL_LINE);
}

// A file which the source seems to have no longer is not removed there, nor the
// source directory.
static void test_majority_remove_source(const char *flags)
{
   new_case("majority-remove-source", flags);
   make_dir("src");
   make_file("src/f", "data");
   Server srv;
   add_majority(srv, HOME_DIR "/t", false);

   xstring args;
   args.vset("-R --Remove-source-files ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(exists("src/f"));
   CHECK(srv.Holds(HOME_DIR "/t/f", "data"));
   check_err("mirror: ." PARTIAL_LINE);
}

// Without -e nothing is asked which is not done but the modes: no error.
static void test_majority_modes_only()
{
   new_case("majority-modes", "");
   make_dir("src");
   make_mode_file("src/new", "new", 0600);
   Server srv;
   add_majority(srv, HOME_DIR "/t", false);

   CHECK(mirror(srv, "-R src t"));
   CHECK(srv.Holds(HOME_DIR "/t/new", "new"));
   CHECK(mode_of(srv, HOME_DIR "/t/new") == 0644);
   check_err("mirror: ." PARTIAL_LINE);
}

// More rejected lines than a parser is given up for: what is left is the NLST
// fallback, and that listing is marked too.
static void test_mirror_all_rejected()
{
   new_case("mirror-all-rejected", "");
   make_dir("src");
   make_file("src/new", "new");
   Server srv;
   srv.ftp.nlst_names = true;
   xstring name;
   name.set("0");
   for(int i = 0; i < 20; i++)
      name.append("\r\njunk");
   srv.ftp.tree.AddFile(HOME_DIR "/t/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/t", name);
   srv.ftp.tree.AddFile(HOME_DIR "/t/stale", "stale");

   CHECK(!mirror(srv, "-R -e src t"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/stale"));
   CHECK(srv.Holds(HOME_DIR "/t/new", "new"));
   CHECK(said("mirror: ." PARTIAL_LINE));
}

#define KEPT_FILE ": skipped, a listing with lines which were not understood does not replace a local file\n"
#define NAMED_MARKED ": skipped, the listing of its directory has lines which were not understood\n"

static mode_t local_mode(const char *path)
{
   struct stat st;
   CHECK(lstat(in_work(path), &st) == 0);
   return st.st_mode & 07777;
}

static bool is_local_file(const char *path, const char *content)
{
   struct stat st;
   if(lstat(in_work(path), &st) != 0 || !S_ISREG(st.st_mode))
      return false;
   xstring got;
   read_file(path, got);
   return got.eq(content);
}

// --flat puts the files of all directories side by side and sorts them by base
// name: those of a marked directory still keep their mode and stay in the source.
static void test_flat_majority_source(const char *flags)
{
   new_case("flat-majority-down", flags);
   const mode_t mask = umask(022);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/good/g", "g");
   srv.ftp.tree.Find(HOME_DIR "/s/good/g")->mode = 0600;
   srv.ftp.tree.Find(OUTSIDE "/keep")->mode = 0600;
   srv.TakeSnapshot();
   add_majority(srv, HOME_DIR "/s/t", false);
   make_dir("got");

   xstring args;
   args.vset("--flat ", flags, " s got", NULL);
   CHECK(!mirror(srv, args));
   CHECK(local_mode("got/g") == 0600);
   CHECK(exists("got/keep") && local_mode("got/keep") == 0644);
   // again: what the target has already is removed from the source
   (void)mirror(srv, args);
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/s/t/x"));
   CHECK(local_mode("got/keep") == 0644);
   CHECK(srv.ftp.tree.Has(HOME_DIR "/s/good/g") == !strstr(flags, "--Remove-source-files"));
   umask(mask);
}

// No directory below a marked one is removed from the source.
static void test_majority_source_dirs(const char *flags)
{
   new_case("majority-source-dirs", flags);
   Server srv;
   srv.ftp.tree.AddDir(OUTSIDE "/empty");
   srv.TakeSnapshot();
   srv.ftp.tree.AddFile(HOME_DIR "/s/good/g", "g");
   add_majority(srv, HOME_DIR "/s/t", false);

   xstring args;
   args.vset("--Remove-source-dirs ", flags, " s got", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/s/t/x"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/s/good"));
}

// A marked listing which calls a name a directory or a link does not replace a
// local file of that name, without -e either.
static void test_majority_local_file(const char *flags)
{
   new_case("majority-local-file", flags);
   Server srv;
   add_majority(srv, HOME_DIR "/s/t", false);
   make_dir("got");
   make_dir("got/t");
   make_file("got/t/x", "mine");

   xstring args;
   args.vset(flags, " s got", NULL);
   CHECK(!mirror(srv, args));
   srv.CheckUntouched();
   CHECK(is_local_file("got/t/x", "mine"));
   CHECK(said("mirror: t/x" KEPT_FILE));
}

static void test_marked_local_link(const char *flags)
{
   new_case("marked-local-link", flags);
   Server srv;
   srv.ftp.nlst_names = true;
   srv.ftp.tree.AddFile(HOME_DIR "/s/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/s", "0\r\njunk");
   srv.ftp.tree.AddLink(HOME_DIR "/s/ln", "elsewhere");
   make_dir("got");
   make_file("got/ln", "mine");

   xstring args;
   args.vset(flags, " s got", NULL);
   CHECK(!mirror(srv, args));
   CHECK(is_local_file("got/ln", "mine"));
   CHECK(said("mirror: ln" KEPT_FILE));
}

// --script writes no command which would do it either.
static void test_marked_local_script(const char *flags)
{
   new_case("marked-local-script", flags);
   Server srv;
   srv.ftp.nlst_names = true;
   srv.ftp.tree.AddFile(HOME_DIR "/s/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/s", "0\r\njunk");
   srv.ftp.tree.AddLink(HOME_DIR "/s/ln", "elsewhere");
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/f", "f");
   make_dir("got");
   make_file("got/ln", "mine");
   make_file("got/d", "mine too");

   xstring args;
   args.vset("--script=plan ", flags, " s got", NULL);
   CHECK(!mirror(srv, args));
   xstring plan;
   read_file("plan", plan);
   CHECK(!strstr(plan, "ln -s") && !strstr(plan, "rm "));
   CHECK(said("mirror: ln" KEPT_FILE));
   CHECK(said("mirror: d" KEPT_FILE));
}

// "x" is named to rm or chmod after it was read in the marked listing: the
// look for the named path gets the same listing.
static void test_named_majority(const char *cmd, const char *line)
{
   new_case("named-majority", cmd);
   Server srv;
   add_majority(srv, HOME_DIR "/t", false);
   CHECK(!command(srv, cmd));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/x"));
   CHECK(said(line));
}

// The listing has an unreadable line and lacks the link "x", which the server
// enters: that "x" is a directory is only a guess then.
static void test_named_unlisted(const char *cmd)
{
   new_case("named-unlisted", cmd);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/keep", "keep");
   srv.ftp.tree.AddFile(HOME_DIR "/t/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/t", "0\r\njunk");
   srv.ftp.tree.AddLink(HOME_DIR "/t/x", OUTSIDE)->hidden = true;
   CHECK(!command(srv, cmd));
   srv.CheckUntouched();
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/x"));
   CHECK(said("t/x" NAMED_MARKED));
   // what the listing calls a file can still be removed
   CHECK(command(srv, "rm -r t/keep"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/keep"));
}

// An honest server, over MLSD: nothing is marked.
static void test_honest_mlsd()
{
   new_case("honest-mlsd", "");
   make_dir("src");
   make_file("src/new", "new");
   Server srv;
   srv.ftp.mlsd = true;
   srv.ftp.tree.AddFile(HOME_DIR "/t/d/f", "f");
   srv.ftp.tree.AddLink(HOME_DIR "/t/d/x", OUTSIDE);
   srv.ftp.tree.AddFile(HOME_DIR "/t/stale", "stale");
   CHECK(mirror(srv, "-R -e src t"));
   check_listed(srv, true);
   srv.CheckUntouched();
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/stale"));
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/d"));
   check_no_error();
   CHECK(command(srv, "rm -r t"));
   srv.CheckUntouched();
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t"));
   check_no_error();
}

// --- what "mirror -e" does not see is not missing ---

// A directory "a" of the source holds only the directory "b", which is not
// listed or is left out as unreadable. It is not an empty one, which
// --no-empty-dirs would leave out and -e would then remove from the target.
static void test_empty_dirs_unlisted(const char *how)
{
   new_case("empty-dirs", how);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/new", "new");
   const bool noaccess = !strncmp(how, "noaccess", 8);
   if(!strcmp(how, "noaccess-files"))
      srv.ftp.tree.AddFile(HOME_DIR "/s/a/secret", "secret", 0);
   else {
      srv.ftp.tree.AddDir(HOME_DIR "/s/a/b", noaccess ? 0 : 0755);
      srv.ftp.tree.AddFile(HOME_DIR "/s/a/b/f", "f");
   }
   if(!strcmp(how, "cwd"))
      srv.ftp.deny_cwd.set(HOME_DIR "/s/a/b");
   if(!strcmp(how, "list"))
      srv.ftp.deny_path.set(HOME_DIR "/s/a/b");
   make_dir("got");
   make_dir("got/a");
   // what the target has of what is not seen
   const char *kept = "got/a/secret";
   if(strcmp(how, "noaccess-files")) {
      make_dir("got/a/b");
      kept = "got/a/b/f";
   }
   make_file(kept, "mine");
   make_file("got/stale", "stale");

   xstring args;
   args.vset("-e --no-empty-dirs ", noaccess ? "--skip-noaccess " : "", "s got", NULL);
   CHECK(mirror(srv, args) == noaccess);
   CHECK(exists(kept));
   CHECK(exists("got/new"));
   CHECK(!exists("got/stale"));
}

// A directory which has nothing in it is still left out, and removed by -e.
static void test_empty_dirs_left_out(const char *flags)
{
   new_case("empty-dirs-left-out", flags);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/new", "new");
   srv.ftp.tree.AddDir(HOME_DIR "/s/empty");
   srv.ftp.tree.AddDir(HOME_DIR "/s/a/b");
   srv.ftp.tree.AddDir(HOME_DIR "/s/made");
   make_dir("got");
   make_dir("got/empty");
   make_dir("got/a");

   xstring args;
   args.vset("-e --no-empty-dirs ", flags, " s got", NULL);
   CHECK(mirror(srv, args));
   CHECK(exists("got/new"));
   CHECK(!exists("got/empty"));
   CHECK(!exists("got/a"));
   CHECK(!exists("got/made"));
   check_no_error();
}

// A directory "a" with files, none of which is to be transferred: it is neither
// made nor removed, nor is anything in it. "a/b" is such a directory one level down.
static void test_empty_dirs_filtered(const char *flags, bool there)
{
   new_case(there ? "empty-dirs-filtered there" : "empty-dirs-filtered", flags);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/new", "new");
   srv.ftp.tree.AddFile(HOME_DIR "/s/a/b/long.txt", "more than one byte", strstr(flags, "noaccess") ? 0 : 0644);
   make_dir("got");
   if(there) {
      make_dir("got/a");
      make_dir("got/a/b");
      make_file("got/a/b/long.txt", "mine");
   }
   make_file("got/stale", "stale");

   xstring args;
   args.vset("--no-empty-dirs ", flags, " s got", NULL);
   CHECK(mirror(srv, args));
   CHECK(exists("got/new"));
   CHECK(exists("got/stale") == !strstr(flags, "-e "));
   CHECK(exists("got/a") == there);
   CHECK(exists("got/a/b/long.txt") == there);
   check_no_error();
}

// --only-existing: the files of "a" are up to date.
static void test_empty_dirs_same()
{
   new_case("empty-dirs-same", "");
   make_dir("src");
   make_dir("src/a");
   make_file("src/a/f", "f");
   make_file("src/top", "new top");
   make_dir("got");
   make_dir("got/a");
   make_file("got/a/f", "f");
   make_file("got/a/stale", "stale");
   make_file("got/top", "old");
   CHECK(run_lftp(SETTINGS "mirror -e --no-empty-dirs --only-existing --ignore-time file:src got"));
   CHECK(exists("got/a/f"));
   CHECK(!exists("got/a/stale"));

   // all of the top directory is up to date
   new_case("empty-dirs-same", "top");
   make_dir("src");
   make_file("src/f", "f");
   make_dir("got");
   make_file("got/f", "f");
   make_file("got/stale", "stale");
   CHECK(run_lftp(SETTINGS "mirror -e --no-empty-dirs --only-existing --ignore-time file:src got"));
   CHECK(exists("got/f"));
   CHECK(!exists("got/stale"));
}

// Everything is left out: no empty target is made.
static void test_empty_dirs_all_filtered()
{
   new_case("empty-dirs-all-filtered", "");
   make_dir("src");
   make_dir("src/a");
   make_file("src/a/long", "more than one byte");
   CHECK(run_lftp(SETTINGS "mirror --no-empty-dirs --size-range=1-5 file:src got"));
   CHECK(!exists("got"));
}

// What the patterns leave out of an SFTP listing is not missing either.
static void test_empty_dirs_sftp(const char *flags, bool kept)
{
   new_case("empty-dirs-sftp", flags);
   make_dir("got");
   make_dir("got/sub");
   make_file("got/sub/l", "mine");
   xstring cmd;
   cmd.vset(SETTINGS "set sftp:connect-program \"'", self_path, "' --mock-sftp links\"; "
            "open sftp://test:pw@mock; mirror -e --no-empty-dirs ", flags, " tree got", NULL);
   CHECK(run_lftp(cmd));
   CHECK(exists("got/stale"));
   CHECK(exists("got/sub/l") == kept);
}

// With --flat the names in a directory which is left out are not known.
static void test_flat_unreadable_dir(const char *how)
{
   new_case("flat-unlisted-dir", how);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/new", "new");
   srv.ftp.tree.AddDir(HOME_DIR "/s/a/b", !strcmp(how, "noaccess") ? 0 : 0755);
   srv.ftp.tree.AddFile(HOME_DIR "/s/a/b/f", "f");
   if(!strcmp(how, "cwd"))
      srv.ftp.deny_cwd.set(HOME_DIR "/s/a/b");
   if(!strcmp(how, "list"))
      srv.ftp.deny_path.set(HOME_DIR "/s/a/b");
   make_dir("got");
   make_file("got/f", "f");

   mirror(srv, "--flat -e --skip-noaccess s got");
   CHECK(exists("got/f"));
   CHECK(exists("got/new"));
}

// An unreadable file is in the source: its copy stays, and the rest is removed.
static void test_flat_unreadable_file()
{
   new_case("flat-unreadable-file", "");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/a/secret", "secret", 0);
   make_dir("got");
   make_file("got/secret", "secret");
   make_file("got/stale", "stale");

   CHECK(mirror(srv, "--flat -e --skip-noaccess s got"));
   CHECK(exists("got/secret"));
   CHECK(!exists("got/stale"));
   check_no_error();
}

// The honest "e/x" shares its name with the doubtful "d/x": with --flat it is
// not fetched either, and that is said.
static void test_flat_same_name()
{
   new_case("flat-same-name", "");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/s/d", "0\r\ndrwxr-xr-x   1 owner group 4096 Jan  1  2020 x");
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/x", "d x");
   srv.ftp.tree.AddFile(HOME_DIR "/s/e/x", "e x");
   make_dir("got");
   make_file("got/x", "mine");

   CHECK(!mirror(srv, "--flat -e s got"));
   CHECK(is_local_file("got/x", "mine"));
   CHECK(said("mirror: d/x" SKIPPED));
   CHECK(said("mirror: e/x: not transferred, with --flat another entry of this name is skipped\n"));
}

// --- --flat and --loop ---

// The next round of --loop goes into the sub-directories again: what the first
// one fetched from them is not missing.
static void test_flat_loop(const char *flags)
{
   new_case("flat-loop", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/f", "f");
   make_file("src/top", "top");
   xstring cmd;
   cmd.vset(SETTINGS "mirror --flat -e --loop --parallel=3 ", flags, " file:src got", NULL);
   CHECK(run_lftp(cmd));
   xstring out;
   read_file("out", out);
   CHECK(strstr(out, "Retrying mirror...") != 0);
   CHECK(exists("got/f"));
   CHECK(exists("got/top"));
}

// Two files of one name: the loop ends, with the same one in every round.
static void test_flat_loop_same_name()
{
   new_case("flat-loop-same-name", "");
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_file("src/d/x", "x");
   make_file("src/e/x", "another x");
   CHECK(run_lftp(SETTINGS "mirror --flat --loop --parallel=3 file:src got"));
   CHECK(exists("got/x"));
   CHECK(said("not transferred, with --flat another file has this name"));
}

// The file which was not chosen is not taken for the one on the target.
static void test_flat_loop_move()
{
   new_case("flat-loop-move", "");
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_file("src/d/x", "x");
   make_file("src/e/x", "another x");
   CHECK(!run_lftp(SETTINGS "mirror --flat --loop --only-missing --Remove-source-files --parallel=3 file:src got"));
   CHECK(exists("got/x"));
   CHECK(exists("src/d/x") != exists("src/e/x"));
   CHECK(said("source file not removed, with --flat another file has this name"));
}

// The second round would find the source empty: everything would be lost.
static void test_loop_move_delete(const char *flags)
{
   new_case("loop-move-delete", flags);
   make_dir("src");
   make_file("src/f", "f");
   xstring cmd;
   cmd.vset(SETTINGS "mirror -e --loop --parallel=3 ", flags, " file:src got", NULL);
   CHECK(!run_lftp(cmd));
   CHECK(exists("src/f") || exists("got/f"));
   CHECK(said("--loop with --delete does not go with"));
}

// With --only-existing too the sub-directories of the source are looked into:
// -e removes no copy of a file which one of them has.
static void test_flat_only_existing()
{
   new_case("flat-only-existing", "");
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/f", "new f");
   make_file("src/d/g", "g");
   make_dir("got");
   make_file("got/f", "old");
   make_file("got/stale", "stale");

   CHECK(run_lftp(SETTINGS "mirror --flat -e --only-existing file:src got"));
   CHECK(is_local_file("got/f", "new f"));
   CHECK(!exists("got/g"));
   CHECK(!exists("got/stale"));
}

// --transfer-all has no set of the files which are the same.
static void test_flat_transfer_all(const char *flags)
{
   new_case("flat-transfer-all", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/f", "f");
   xstring cmd;
   cmd.vset(SETTINGS "mirror --flat --transfer-all ", flags, " file:src got", NULL);
   CHECK(run_lftp(cmd));
   CHECK(exists("got/f"));
}

// The next round of --loop removes no source file which the last one removed.
static void test_loop_remove_source(const char *flags)
{
   new_case("loop-remove-source", flags);
   make_dir("src");
   make_file("src/f", "f");
   CHECK(symlink("f", in_work("src/l")) == 0);
   xstring cmd;
   cmd.vset(SETTINGS "mirror --Remove-source-files --loop --parallel=3 ", flags, " file:src got", NULL);
   CHECK(run_lftp(cmd));
   xstring out;
   read_file("out", out);
   CHECK(strstr(out, "Retrying mirror...") != 0);
   CHECK(!exists("src/f"));
   CHECK(!exists("src/l"));
   CHECK(exists("got/f"));
   check_no_error();
}

// The listing of the target has a rejected line until "new" is uploaded. The
// next round of --loop lists it anew, and sets the modes again.
static void mend_listing(MockFtpServer &ftp, const char *line)
{
   if(strncmp(line, "STOR ", 5) || !strstr(line, "new"))
      return;
   ftp.tree.Remove(HOME_DIR "/t/0\r\njunk");
   ftp.on_line = 0;
   make_mode_file("src/second", "second", 0600);
}

static void test_loop_marked()
{
   new_case("loop-marked", "");
   make_dir("src");
   make_mode_file("src/new", "new", 0600);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/t", "0\r\njunk");
   srv.ftp.on_line = mend_listing;

   CHECK(mirror(srv, "-R --ignore-time --loop --parallel=3 src t"));
   CHECK(mode_of(srv, HOME_DIR "/t/new") == 0644);
   CHECK(mode_of(srv, HOME_DIR "/t/second") == 0600);
   check_err("mirror: ." PARTIAL_LINE);
}

// The first round replaces the link "f" of the target and sets the mode. Before
// the next one the link is there again, and the server no longer removes it:
// its mode stays. The third round finds the two sides alike.
static int relink_step;

static void relink(MockFtpServer &ftp, const char *line)
{
   if(relink_step == 0 && !strncmp(line, "SITE CHMOD ", 11)) {
      relink_step = 1;
      make_mode_file("src/f", "longer data", 0600);
   } else if(relink_step == 1 && !strncmp(line, "LIST", 4)) {
      relink_step = 2;
      CHECK(ftp.tree.Remove(HOME_DIR "/t/f"));
      ftp.tree.AddLink(HOME_DIR "/t/f", OUTSIDE "/keep");
      ftp.deny_dele = true;
   } else if(relink_step == 2 && !strncmp(line, "LIST", 4)) {
      relink_step = 3;
      CHECK(ftp.tree.Remove(HOME_DIR "/t/f"));
      ftp.tree.AddFile(HOME_DIR "/t/f", "longer data");
   }
}

static void test_loop_replaced_link()
{
   new_case("loop-replaced-link", "");
   make_dir("src");
   make_mode_file("src/f", "data", 0600);
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/t/f", OUTSIDE "/keep");
   relink_step = 0;
   srv.ftp.on_line = relink;

   mirror(srv, "-R --ignore-time --loop --parallel=3 src t");
   CHECK(relink_step == 3);
   CHECK(mode_of(srv, OUTSIDE "/keep") == 0644);
}

// --- a link below the top directory, and --scan-all-first ---

static void test_chmod_nested_link(const char *flags)
{
   new_case("chmod-nested-link", flags);
   make_dir("src");
   make_dir("src/a");
   make_mode_file("src/a/f", "data", 0600);
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/t/a/f", OUTSIDE "/keep");
   xstring args;
   args.vset("-R --overwrite ", flags, " src t", NULL);
   mirror(srv, args);
   CHECK(mode_of(srv, OUTSIDE "/keep") == 0644);
}

// The link "tree/sub/l" of the SFTP mock points to "keep/precious".
static void test_sftp_nested_mode(const char *flags)
{
   new_case("sftp-nested-mode", flags);
   make_dir("src");
   make_dir("src/sub");
   make_mode_file("src/sub/l", "data", 0600);
   xstring log_path, cmd, log;
   log_path.set(in_work("sftp.log"));
   cmd.vset(SETTINGS "set sftp:connect-program \"'", self_path, "' --mock-sftp 'links,", log_path.get(),
            "'\"; open sftp://test:pw@mock; mirror -R -e --overwrite ", flags, " src tree", NULL);
   run_lftp(cmd);
   read_file("sftp.log", log);
   CHECK(strstr(log, "REMOVE tree/stale\n") != 0 || strstr(log, "REMOVE /home/test/tree/stale\n") != 0);
   const bool changed = strstr(log, "SETSTAT tree/sub/l\n") != 0 || strstr(log, "SETSTAT /home/test/tree/sub/l\n") != 0
                        || strstr(log, "SETSTAT ./sub/l\n") != 0 || strstr(log, "SETSTAT sub/l\n") != 0;
   CHECK(!changed);
   if(changed)
      fprintf(stderr, "%s", log.get());
}

// What the SFTP server was asked for: "mode" is the tree of the mock server.
static void sftp_log_of(const char *mode, const char *commands, xstring &log)
{
   xstring log_path, cmd;
   log_path.set(in_work("sftp.log"));
   cmd.vset(SETTINGS "set sftp:connect-program \"'", self_path, "' --mock-sftp '", mode, ",", log_path.get(),
            "'\"; open sftp://test:pw@mock; ", commands, NULL);
   run_lftp(cmd);
   read_file("sftp.log", log);
}

// An excluded name with a slash is no more an entry of the listing than another one.
static void test_sftp_excluded_outside()
{
   new_case("sftp-excluded-outside", "");
   make_dir("src");
   make_file("src/new", "new");
   xstring log;
   sftp_log_of("hostile", "mirror -R -e --delete-excluded -x evil src .", log);
   CHECK(strstr(log, "new") != 0);
   CHECK(!strstr(log, "evil"));
}

// The patterns hold for a cached listing too.
static void test_sftp_cached_excluded()
{
   new_case("sftp-cached-excluded", "");
   make_dir("src");
   make_file("src/new", "new");
   xstring log;
   sftp_log_of("links", "set cache:enable yes; mirror tree copy; mirror -R -e --use-cache -x ^stale$ -X sub/ src tree", log);
   CHECK(strstr(log, "new") != 0);
   CHECK(!strstr(log, "REMOVE"));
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

// --- --flat: the target of a file of a sub-directory has its base name ---

#define SHARED ": source file not removed, with --flat another file has this name\n"

// A link of a server is replaced, or with --overwrite written through.
static void test_flat_target_link(const char *flags)
{
   new_case("flat-target-link", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/f", "data");
   Server srv;
   srv.ftp.tree.AddLink(HOME_DIR "/t/f", OUTSIDE "/keep");
   xstring args;
   args.vset("-R --flat ", flags, " src t", NULL);
   CHECK(mirror(srv, args));
   if(strstr(flags, "--overwrite")) {
      CHECK(srv.IsLink(HOME_DIR "/t/f"));
      CHECK(!strstr(srv.ftp.log, " DELE "));
   } else {
      srv.CheckUntouched();
      CHECK(srv.Holds(HOME_DIR "/t/f", "data"));
   }
}

// A local link is replaced in either case.
static void test_flat_local_link(const char *flags)
{
   new_case("flat-local-link", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/f", "data");
   make_dir("got");
   make_file("kept", "kept");
   CHECK(symlink("../kept", in_work("got/f")) == 0);
   xstring cmd;
   cmd.vset(SETTINGS "mirror --flat ", flags, " file:src got", NULL);
   CHECK(run_lftp(cmd));
   struct stat st;
   CHECK(lstat(in_work("got/f"), &st) == 0 && S_ISREG(st.st_mode));
   CHECK(is_local_file("kept", "kept"));
}

// --only-existing: the file which the target has is sent, not only its mode.
static void test_flat_only_existing_there()
{
   new_case("flat-only-existing-upload", "");
   make_dir("src");
   make_dir("src/d");
   make_mode_file("src/d/f", "new data", 0600);
   make_mode_file("src/d/g", "g", 0640);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/f", "old");
   CHECK(mirror(srv, "-R --flat --only-existing src t"));
   CHECK(srv.Holds(HOME_DIR "/t/f", "new data"));
   CHECK(mode_of(srv, HOME_DIR "/t/f") == 0600);
   CHECK(!srv.ftp.tree.Has(HOME_DIR "/t/g"));
   CHECK(srv.ftp.Saw("SITE CHMOD 600 ./f"));
   CHECK(!srv.ftp.Saw("SITE CHMOD 640 ./g"));
}

// Over SFTP "tree" of the mock has a link "dl" and a file "f1".
static void test_flat_sftp()
{
   new_case("flat-sftp", "");
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/dl", "data");
   CHECK(symlink("elsewhere", in_work("src/d/f1")) == 0);
   xstring log_path, cmd, log;
   log_path.set(in_work("sftp.log"));
   cmd.vset(SETTINGS "set sftp:connect-program \"'", self_path, "' --mock-sftp 'tree,", log_path.get(),
            "'\"; open sftp://test:pw@mock; mirror -v -R --flat src tree", NULL);
   run_lftp(cmd);   // the mock takes no upload, so this fails
   read_file("sftp.log", log);
   CHECK(strstr(log, "REMOVE /home/test/tree/dl\n") || strstr(log, "REMOVE tree/dl\n"));
   // The link is not replaced, with --flat or without: mvJob has sent SYMLINK
   // before it is told to remove the target. But the entry is found.
   xstring out;
   read_file("out", out);
   CHECK(strstr(out, "Removing old file `f1'") != 0);
}

// Two files of one name are not continued over one another.
static void test_flat_twins_continue()
{
   new_case("flat-twins-continue", "");
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_old_file("src/d/x", "0123456789");
   make_old_file("src/e/x", "abcdefghijklmnop");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/x", "01");
   CHECK(mirror(srv, "-R --flat --continue src t"));
   CHECK(srv.Holds(HOME_DIR "/t/x", "0123456789") || srv.Holds(HOME_DIR "/t/x", "abcdefghijklmnop"));
}

// --Remove-source-files with two source files of one name: what the target holds
// under it is not known, so both stay. `there': the target has it already.
static void test_flat_twins(const char *flags, bool there)
{
   new_case(there ? "flat-twins-there" : "flat-twins-new", flags);
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_old_file("src/d/x", "here");
   make_old_file("src/e/x", there ? "here" : "another");
   make_old_file("src/top", "top");
   Server srv;
   if(there)
      srv.ftp.tree.AddFile(HOME_DIR "/t/x", "here");
   xstring args;
   args.vset("-R --flat --Remove-source-files ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   CHECK(exists("src/d/x"));
   CHECK(exists("src/e/x"));
   CHECK(!exists("src/top"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/t/x"));
   CHECK(said("mirror: d/x" SHARED));
   CHECK(said("mirror: e/x" SHARED));
}

static void test_flat_twins_local(const char *flags, bool there)
{
   new_case(there ? "flat-twins-local-there" : "flat-twins-local-new", flags);
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_old_file("src/d/x", "here");
   make_old_file("src/e/x", there ? "here" : "another");
   make_old_file("src/top", "top");
   make_dir("got");
   if(there)
      make_old_file("got/x", "here");
   xstring cmd;
   cmd.vset(SETTINGS "mirror --flat --Remove-source-files ", flags, " file:src got", NULL);
   CHECK(!run_lftp(cmd));
   CHECK(exists("src/d/x"));
   CHECK(exists("src/e/x"));
   CHECK(!exists("src/top"));
   CHECK(exists("got/x"));
   CHECK(said("mirror: d/x" SHARED));
   CHECK(said("mirror: e/x" SHARED));
}

static void test_flat_twin_links()
{
   new_case("flat-twin-links", "");
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   CHECK(symlink("one", in_work("src/d/l")) == 0);
   CHECK(symlink("two", in_work("src/e/l")) == 0);
   CHECK(!run_lftp(SETTINGS "mirror --flat --Remove-source-files file:src got"));
   CHECK(exists("src/d/l"));
   CHECK(exists("src/e/l"));
}

#define OTHER_SIZE ": source file not removed, with --flat the target's file is not known to have its size\n"
#define NOT_ALL ": source file not removed, with --flat not every name of the source is known\n"

static int said_times(const char *line)
{
   xstring err;
   read_file("err", err);
   int n = 0;
   for(const char *s = err; (s = strstr(s, line)) != 0; s++)
      n++;
   if(n != 1)
      fprintf(stderr, "%s", err.get());
   return n;
}

// Nothing is continued with --flat: the target has the content of d/x, and e/x,
// which is larger and older than it, is sent whole.
static void test_flat_no_continue(const char *flags)
{
   new_case("flat-no-continue", flags);
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_old_file("src/d/x", "0123456789");
   make_old_file("src/e/x", "abcdefghijklmnop");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/x", "0123456789");
   xstring args;
   args.vset("-R --flat --continue ", flags, " src t", NULL);
   if(strstr(flags, "--script")) {
      CHECK(mirror(srv, args));
      xstring script;
      read_file("script", script);
      CHECK(strstr(script, "get ") != 0);
      CHECK(!strstr(script, " -c "));
      return;
   }
   const bool move = strstr(flags, "--Remove-source-files") != 0;
   CHECK(mirror(srv, args) == !move);
   CHECK(srv.Holds(HOME_DIR "/t/x", "abcdefghijklmnop"));
   CHECK(exists("src/d/x"));
   CHECK(exists("src/e/x") == !move);
   if(move)
      CHECK(said("mirror: d/x" SHARED));
}

// The same for two new files with --loop.
static void test_flat_no_continue_loop(bool move)
{
   new_case("flat-no-continue-loop", move ? "--Remove-source-files" : "");
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_old_file("src/d/x", "0123456789");
   make_old_file("src/e/x", "abcdefghijklmnop");
   Server srv;
   xstring args;
   args.vset("-R --flat --continue --loop ", move ? "--Remove-source-files" : "", " src t", NULL);
   CHECK(mirror(srv, args) == !move);
   CHECK(srv.Holds(HOME_DIR "/t/x", "0123456789"));
   CHECK(exists("src/d/x") == !move);
   CHECK(exists("src/e/x"));
   if(move)
      CHECK(said_times("mirror: e/x" SHARED) == 1);
}

// Where only names were compared, a file whose size the target's file does not
// have stays: that file may be another one of its name, which is excluded.
static void test_flat_unproven(const char *flags, bool local)
{
   new_case(local ? "flat-unproven-local" : "flat-unproven", flags);
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_old_file("src/d/x", "d");
   make_old_file("src/e/x", "from e");
   Server srv;
   xstring cmd;
   if(local) {
      make_dir("got");
      make_file("got/x", "from e");
      cmd.vset(SETTINGS "mirror --flat --Remove-source-files ", flags, " -x '^e/' file:src got", NULL);
      CHECK(!run_lftp(cmd));
   } else {
      srv.ftp.tree.AddFile(HOME_DIR "/t/x", "from e");
      cmd.vset("-R --flat --Remove-source-files ", flags, " -x '^e/' src t", NULL);
      CHECK(!mirror(srv, cmd));
   }
   CHECK(exists("src/d/x"));
   CHECK(said("mirror: d/x" OTHER_SIZE));
}

static void test_flat_same_size()
{
   new_case("flat-same-size", "");
   make_dir("src");
   make_dir("src/d");
   make_old_file("src/d/x", "here");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/x", "here");
   CHECK(mirror(srv, "-R --flat --only-missing --Remove-source-files src t"));
   CHECK(!exists("src/d/x"));
}

// A directory of the source is not listed: a file of the same name there may be
// what the target has, so nothing which was not sent is removed.
static void test_flat_unlisted_keeps(const char *on_target)
{
   new_case("flat-unlisted-keeps", on_target);
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/s/d/x", "d");
   srv.ftp.tree.AddFile(HOME_DIR "/s/e/x", "from e");
   srv.ftp.deny_path.set(HOME_DIR "/s/e");
   make_dir("got");
   make_file("got/x", on_target);
   CHECK(!mirror(srv, "--flat --only-missing --Remove-source-files s got"));
   CHECK(srv.ftp.tree.Has(HOME_DIR "/s/d/x"));
   CHECK(said("mirror: d/x" NOT_ALL));
}

// The listing gives the source's size, the server another one.
static void test_flat_server_size()
{
   new_case("flat-server-size", "");
   make_dir("src");
   make_dir("src/d");
   make_old_file("src/d/x", "data");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/x", "another one")->hidden = true;
   srv.ftp.tree.AddFile(HOME_DIR "/t/0", "0")->hidden = true;
   srv.ftp.tree.AddRaw(HOME_DIR "/t", "0\r\n-rw-r--r--   1 owner group 4 Jan  1  2035 x");
   CHECK(!mirror(srv, "-R --flat --only-missing --Remove-source-files src t"));
   CHECK(exists("src/d/x"));
   CHECK(said("mirror: d/x: source file not removed, the server gives another size"));
}

// d/x is on the target and e/x is new: d/x stays, and it is said.
static void test_flat_same_and_new(const char *flags)
{
   new_case("flat-same-and-new", flags);
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_old_file("src/d/x", "here");
   make_old_file("src/e/x", "another");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/x", "here");
   xstring args;
   args.vset("-R --flat --Remove-source-files ", flags, " src t", NULL);
   CHECK(!mirror(srv, args));
   CHECK(exists("src/d/x"));
   CHECK(!exists("src/e/x"));
   CHECK(srv.Holds(HOME_DIR "/t/x", "another"));
   CHECK(said_times("mirror: d/x" SHARED) == 1);
}

// --loop: a file which was removed because the target has it is not replaced by
// one of its name which appears later.
static void test_flat_loop_removed_twin()
{
   new_case("flat-loop-removed-twin", "");
   make_dir("src");
   make_dir("src/d");
   make_old_file("src/d/x", "here");
   make_file("src/top", "top");
   make_file("grow", "test -e grown || { mkdir src/e && echo newer >src/e/x; touch grown; }\n");
   Server srv;
   srv.ftp.tree.AddFile(HOME_DIR "/t/x", "here");
   CHECK(!mirror(srv, "-R --flat --loop --Remove-source-files --on-change='!sh grow' src t"));
   CHECK(exists("src/e/x"));
   CHECK(srv.Holds(HOME_DIR "/t/x", "here"));
   CHECK(said("mirror: e/x" SHARED));
}

// "changed after mirror start" holds for the files of sub-directories too: the
// second file of a name does not overwrite what the first has written.
static void test_flat_changed_target()
{
   new_case("flat-changed-target", "");
   make_dir("src");
   make_dir("src/d");
   make_dir("src/e");
   make_file("src/d/x", "from d");
   make_file("src/e/x", "from e, longer");
   make_dir("got");
   make_file("got/x", "old");
   CHECK(run_lftp(SETTINGS "mirror --flat file:src got"));
   CHECK(is_local_file("got/x", "from d"));
}

// --- --loop: the next rounds end ---

// --on-change grows the source after each of the first four rounds which did
// something, so that there are six rounds.
static void test_loop_rounds(int parallel, const char *flags)
{
   xstring opts;
   if(parallel)
      opts.setf("--parallel=%d %s", parallel, flags);
   else
      opts.set(flags);
   new_case("loop-rounds", opts);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/f", "f");
   make_file("src/top", "top");
   const bool flat = strstr(flags, "--flat") != 0;
   // With --scan-all-first and --parallel an upload can overtake the mkdir of
   // its directory, so no directory is made then.
   const bool new_dirs = !(parallel > 1 && strstr(flags, "--scan-all-first"));
   xstring grow;
   grow.vset("for i in 1 2 3 4; do\n"
      "  test -e src/n$i && continue\n"
      "  g=src", new_dirs ? "/g$i; mkdir $g" : "", "\n"
      "  echo n >src/n$i && echo a >$g/a$i && echo b >$g/b$i && echo c >$g/c$i && echo m >src/d/m$i\n"
      "  break\n"
      "done\n", NULL);
   make_file("grow", grow);
   Server srv;
   if(!new_dirs)
      srv.ftp.tree.AddDir(HOME_DIR "/t/d");
   xstring args;
   args.vset("-R --loop --ignore-time --on-change='!sh grow' ", opts.get(), " src t", NULL);
   run_limit = 20;
   CHECK(mirror(srv, args));
   run_limit = 60;
   CHECK(srv.ftp.tree.Has(flat ? HOME_DIR "/t/f" : HOME_DIR "/t/d/f"));
   CHECK(srv.ftp.tree.Has(flat || !new_dirs ? HOME_DIR "/t/c4" : HOME_DIR "/t/g4/c4"));
   CHECK(srv.ftp.tree.Has(flat ? HOME_DIR "/t/m4" : HOME_DIR "/t/d/m4"));
   CHECK(srv.ftp.max_stores <= (parallel ? parallel : 1));
   check_no_error();
}

// Local to local, a tree with a sub-directory.
static void test_loop_local(const char *flags)
{
   new_case("loop-local", flags);
   make_dir("src");
   make_dir("src/d");
   make_file("src/d/f", "f");
   make_file("src/top", "top");
   xstring cmd;
   cmd.vset(SETTINGS "mirror -R --loop ", flags, " src file:got", NULL);
   run_limit = 20;
   CHECK(run_lftp(cmd));
   run_limit = 60;
   xstring out;
   read_file("out", out);
   CHECK(strstr(out, "Retrying mirror...") != 0);
   CHECK(exists("got/d/f"));
   CHECK(exists("got/top"));
}

int main(int argc, char **argv)
{
   private_home(argv);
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
   test_get_E_refused();
   test_chmod_leading_space();
   test_honest_link();
   for(size_t i = 0; i < sizeof(some) / sizeof(some[0]); i++) {
      for(int up = 0; up < 2; up++) {
         test_mirror_forged_target(some[i], up != 0, false, false);
         test_mirror_forged_target(some[i], up != 0, true, false);
      }
      test_mirror_other_name(some[i]);
      test_chmod_followed_dir(some[i]);
   }
   test_mirror_forged_target("", true, false, true);
   test_mirror_forged_target("", true, true, true);
   test_mirror_forged_source("--Remove-source-files", false);
   test_mirror_forged_source("--Remove-source-files --depth-first", true);
   test_mirror_forged_source("-e", false);
   test_mirror_forged_source("-e --scan-all-first", true);
   test_chmod_dir_link("--overwrite", false);
   test_chmod_dir_link("", true);
   test_chmod_file_link("--overwrite", false);
   test_chmod_file_link("", true);
   test_chmod_replaced_link("");
   test_chmod_replaced_link("-e");
   test_mirror_leading_space();
   test_proxy_bare_link("");
   test_proxy_bare_link("--depth-first");
   test_proxy_bare_link_rm();
   test_proxy_bare_link_download();
   test_flat_list_error(true);
   test_flat_list_error(false);
   test_flat_skipped_source("");
   test_flat_skipped_dir("");
   test_flat_skipped_target("");
   test_flat_skipped_target("-p");
   test_flat_target_dir("");
   test_flat_target_dir("-p");
   const char *const patterns[] = { "-i '[.]txt$'", "-x '^d$'" };
   for(size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
      for(size_t j = 0; j < sizeof(some) / sizeof(some[0]); j++)
         test_excluded_source(patterns[i], some[j]);
      test_excluded_source_flat(patterns[i]);
      test_excluded_source_below(patterns[i]);
   }
   const char *const split_off[] = { "-i '[.]txt$'", "-x ' -> $'" };
   for(size_t i = 0; i < sizeof(split_off) / sizeof(split_off[0]); i++) {
      for(int split = 0; split < 2; split++) {
         test_excluded_target(split_off[i], "", split != 0, false);
         test_excluded_target(split_off[i], "", split != 0, true);
         test_excluded_forged_source(split_off[i], "-e", split != 0);
         test_excluded_forged_source(split_off[i], "--Remove-source-files", split != 0);
      }
      test_excluded_target(split_off[i], "--depth-first", true, true);
      test_excluded_target(split_off[i], "--scan-all-first", true, true);
   }
   test_remove_source_doubtful_target("");
   test_remove_source_doubtful_target("-p");
   test_remove_source_doubtful_target("--depth-first");
   const char *const moving[] = { "", "--scan-all-first", "--depth-first", "--flat", "--parallel=3",
      "--loop", "--no-empty-dirs" };
   for(size_t i = 0; i < sizeof(moving) / sizeof(moving[0]); i++) {
      test_remove_source_forged(moving[i], false);
      test_remove_source_forged(moving[i], true);
   }
   test_remove_source_forged_below("", false);
   test_remove_source_forged_below("--scan-all-first", false);
   test_remove_source_forged_below("--flat", true);
   test_remove_source_server_to_server("--Remove-source-files", false);
   test_remove_source_server_to_server("--Remove-source-files", true);
   test_remove_source_server_to_server("--Move", false);
   test_remove_source_move_dirs();
   test_remove_source_other_size();
   test_remove_source_no_size();
   test_remove_source_any_size("--ignore-size");
   test_remove_source_any_size("--only-newer");
   test_remove_source_any_size("--only-missing");
   test_remove_source_any_size("--ascii");
   test_remove_source_requests(true);
   test_remove_source_requests(false);
   test_remove_source_script();
   test_remove_source_loop();
   test_remove_source_link_there();
   test_remove_source_link_failed();
   test_remove_source_local_link_failed();
   test_remove_source_http(false, "");
   test_remove_source_http(true, "");
   test_remove_source_http(false, "--scan-all-first");
   test_remove_source_http(true, "--scan-all-first");

   for(int mlsd = 0; mlsd < 2; mlsd++) {
      test_rm_majority("rm -r t", mlsd != 0);
      test_rm_majority("rm -rf t", mlsd != 0);
      test_chmod_majority(mlsd != 0);
      const char *const marked[] = { "", "--delete-first", "--depth-first", "--scan-all-first", "--no-empty-dirs",
         "-x '^q$' --delete-excluded" };
      for(size_t i = 0; i < sizeof(marked) / sizeof(marked[0]); i++)
         test_mirror_majority_target(marked[i], mlsd != 0);
      for(size_t i = 0; i < sizeof(some) / sizeof(some[0]); i++) {
         test_mirror_majority_entered(some[i], mlsd != 0);
         test_mirror_majority_source(xstring::format("-e %s", some[i]), mlsd != 0);
         test_mirror_majority_source(xstring::format("--Remove-source-files %s", some[i]), mlsd != 0);
      }
   }
   test_rm_majority_below();
   for(size_t i = 0; i < sizeof(some) / sizeof(some[0]); i++) {
      test_mirror_majority_below(some[i]);
      test_mirror_majority_target_below(some[i]);
      test_majority_remove_source(some[i]);
   }
   test_mirror_majority_below("--flat");
   test_mirror_majority_below("-i . ");
   test_majority_modes_only();
   test_flat_majority_source("");
   test_flat_majority_source("--Remove-source-files");
   test_majority_source_dirs("");
   test_majority_source_dirs("--depth-first");
   const char *const replacing[] = { "", "--depth-first", "--scan-all-first", "--no-empty-dirs" };
   for(size_t i = 0; i < sizeof(replacing) / sizeof(replacing[0]); i++) {
      test_majority_local_file(replacing[i]);
      test_marked_local_link(replacing[i]);
      test_marked_local_script(replacing[i]);
   }
   test_named_majority("glob -a rm -r t/*", "t/x" NAMED_MARKED);
   test_named_majority("glob -d rm -r t/*", "t/x" NAMED_MARKED);
   test_named_majority("rm -rf t/x", "t/x" NAMED_MARKED);
   test_named_majority("chmod -R 700 t/x", "t/x" NAMED_MARKED);
   test_named_unlisted("rm -r t/x");
   test_named_unlisted("chmod -R 700 t/x");
   test_mirror_all_rejected();
   test_honest_mlsd();
   const char *const unlisted[] = { "cwd", "list", "noaccess", "noaccess-files" };
   for(size_t i = 0; i < sizeof(unlisted) / sizeof(unlisted[0]); i++)
      test_empty_dirs_unlisted(unlisted[i]);
   test_empty_dirs_left_out("");
   test_empty_dirs_left_out("--skip-noaccess");
   for(size_t i = 0; i < 3; i++)
      test_flat_unreadable_dir(unlisted[i]);
   test_flat_unreadable_file();
   test_flat_same_name();
   const char *const filters[] = { "--size-range=1-5", "-x long", "--skip-noaccess" };
   for(size_t i = 0; i < sizeof(filters) / sizeof(filters[0]); i++) {
      xstring flags;
      for(int there = 0; there < 2; there++) {
         test_empty_dirs_filtered(filters[i], there != 0);
         flags.vset("-e ", filters[i], NULL);
         test_empty_dirs_filtered(flags, there != 0);
      }
   }
   test_empty_dirs_same();
   test_empty_dirs_all_filtered();
   test_empty_dirs_sftp("-x ^sub/l$", true);
   test_empty_dirs_sftp("-x ^sub/l$ --delete-excluded", false);
   test_flat_loop("");
   test_flat_loop_same_name();
   test_flat_loop_move();
   test_loop_move_delete("--Remove-source-files");
   test_loop_move_delete("--Remove-source-dirs");
   test_loop_move_delete("--Move");
   test_flat_only_existing();
   test_flat_transfer_all("");
   test_flat_transfer_all("-e");
   test_flat_target_link("");
   test_flat_target_link("--overwrite");
   test_flat_local_link("");
   test_flat_local_link("--overwrite");
   test_flat_only_existing_there();
   test_flat_sftp();
   test_flat_twins_continue();
   const char *const twins[] = { "--only-missing", "--only-missing --loop", "--only-missing --parallel=3", "" };
   for(size_t i = 0; i < sizeof(twins) / sizeof(twins[0]); i++) {
      test_flat_twins(twins[i], true);
      test_flat_twins_local(twins[i], true);
   }
   test_flat_twins("", false);
   test_flat_twins("--parallel=3", false);
   test_flat_twins("--transfer-all", false);
   test_flat_twins_local("", false);
   test_flat_twins_local("--transfer-all", false);
   test_flat_twin_links();
   test_flat_no_continue("");
   test_flat_no_continue("--Remove-source-files");
   test_flat_no_continue("--script=script");
   test_flat_no_continue_loop(false);
   test_flat_no_continue_loop(true);
   const char *const named[] = { "--only-missing", "--only-missing --loop", "--ignore-size", "--only-newer", "--ascii" };
   for(size_t i = 0; i < sizeof(named) / sizeof(named[0]); i++)
      test_flat_unproven(named[i], false);
   test_flat_unproven("--only-missing", true);
   test_flat_same_size();
   test_flat_unlisted_keeps("from e");
   test_flat_unlisted_keeps("D");
   test_flat_server_size();
   test_flat_same_and_new("");
   test_flat_same_and_new("--loop");
   test_flat_loop_removed_twin();
   test_flat_changed_target();
   const char *const rounds[] = { "", "--depth-first", "--scan-all-first", "--flat" };
   for(int parallel = 1; parallel <= 3; parallel++) {
      for(size_t i = 0; i < sizeof(rounds) / sizeof(rounds[0]); i++)
         test_loop_rounds(parallel, rounds[i]);
   }
   test_loop_rounds(0, "");
   test_loop_local("");
   test_loop_local("--parallel=1");
   test_loop_remove_source("");
   test_loop_remove_source("--transfer-all");
   test_loop_marked();
   test_loop_replaced_link();
   test_chmod_nested_link("--scan-all-first");
   test_chmod_nested_link("-e --scan-all-first");
   test_chmod_nested_link("-e -L --scan-all-first");
   test_sftp_nested_mode("--scan-all-first");
   test_sftp_excluded_outside();
   test_sftp_cached_excluded();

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
