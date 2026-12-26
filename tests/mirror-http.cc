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

// What mirror writes, with an HTTP server: a redirect puts the server's text
// into the URL of the session, and a request which is not answered yet keeps
// mirror in one state. And what mirror, rm and rmdir remove: a WebDAV server
// takes a collection with all below it, so a directory is removed only when the
// server has just said that it is empty. lftp runs as a child and the server is
// stepped here meanwhile. lftp-mirror-script covers what needs no server.

#include <config.h>
#include <ctype.h>
#include <limits.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <termios.h>
#include "api-mock-fs.h"
#include "private-home.h"

static int failures;
static const char *case_name = "";

#define CHECK(cond) \
   do { \
      if(!(cond)) { \
         fprintf(stderr, "FAIL %s: line %d: %s\n", case_name, __LINE__, #cond); \
         failures++; \
      } \
   } while(0)

static char lftp_path[PATH_MAX];
static xstring top_dir;    // every case has a directory of its own below it
static xstring work_dir;   // the current directory of lftp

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
   CHECK(mkdir(path, 0755) == 0);
}

static void make_file(const char *path)
{
   FILE *f = fopen(path, "w");
   CHECK(f != 0);
   if(f) {
      fputs("data\n", f);
      fclose(f);
   }
}

static bool exists(const char *path)
{
   struct stat st;
   return lstat(path, &st) == 0;
}

static void read_file(const char *path, xstring &out)
{
   out.set("");
   FILE *f = fopen(path, "r");
   if(!f)
      return;
   char buf[4096];
   size_t n;
   while((n = fread(buf, 1, sizeof(buf), f)) > 0)
      out.append(buf, n);
   fclose(f);
}

static void new_case(const char *name)
{
   case_name = name;
   work_dir.setf("%s/%s", top_dir.get(), name);
   make_dir(work_dir);
}

enum output_t {
   SEPARATE,   // standard output to "out", standard error to "err"
   ONE_FILE,   // both to "out", as with 2>&1
   TERMINAL    // a pseudo terminal, read into `screen`
};

struct Lftp {
   pid_t pid;
   int pty;
   int status;   // of waitpid(); -1 while it runs
   xstring screen;

   Lftp(const char *opt, const char *arg, output_t output) : pid(-1), pty(-1), status(-1)
   {
      screen.set("");
      const char *slave = 0;
      if(output == TERMINAL) {
         pty = posix_openpt(O_RDWR | O_NOCTTY);
         CHECK(pty >= 0 && grantpt(pty) == 0 && unlockpt(pty) == 0 && fcntl(pty, F_SETFL, O_NONBLOCK) == 0);
         slave = ptsname(pty);
         CHECK(slave != 0);
      }
      pid = fork();
      CHECK(pid >= 0);
      if(pid != 0)
         return;
      if(chdir(work_dir) != 0)
         _exit(126);
      if(output == TERMINAL) {
         setsid();
         int fd = open(slave, O_RDWR);   // becomes the controlling terminal
         struct winsize ws;
         memset(&ws, 0, sizeof(ws));
         ws.ws_row = 24;
         ws.ws_col = 200;
         if(fd < 0 || ioctl(fd, TIOCSWINSZ, &ws) != 0)
            _exit(126);
         dup2(fd, 0);
         dup2(fd, 1);
         dup2(fd, 2);
      } else {
         int in = open("/dev/null", O_RDONLY);
         int out = open("out", O_WRONLY | O_CREAT | O_TRUNC, 0644);
         dup2(in, 0);
         dup2(out, 1);
         dup2(output == ONE_FILE ? out : open("err", O_WRONLY | O_CREAT | O_TRUNC, 0644), 2);
      }
      for(int fd = 3; fd < 1024; fd++)   // the sockets of the server
         close(fd);
      execl(lftp_path, "lftp", opt, arg, static_cast<const char *>(0));
      _exit(127);
   }
   ~Lftp()
   {
      if(status == -1 && pid > 0) {
         kill(pid, SIGKILL);
         waitpid(pid, &status, 0);
      }
      if(pty >= 0)
         close(pty);
   }
   void ReadScreen()
   {
      if(pty < 0)
         return;
      char buf[4096];
      ssize_t n;
      while((n = read(pty, buf, sizeof(buf))) > 0)
         screen.append(buf, n);
   }
   bool Ended()
   {
      ReadScreen();
      if(status == -1) {
         int st;
         if(waitpid(pid, &st, WNOHANG) == pid) {
            status = st;
            ReadScreen();
         }
      }
      return status != -1;
   }
   bool Succeeded() const { return status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0; }
};

// Answers requests until done() is true.
template<typename F> static bool serve_until(MockHttpServer &srv, Lftp &lftp, F done)
{
   const double deadline = now() + 60;   // a sanitizer build is slow
   while(!done()) {
      if(now() >= deadline)
         return false;
      srv.Step();
      lftp.ReadScreen();
      usleep(1000);
   }
   return true;
}

static bool finish(MockHttpServer &srv, Lftp &lftp)
{
   return serve_until(srv, lftp, [&lftp] { return lftp.Ended(); });
}

static const char *server_url(const MockHttpServer &srv, const char *path)
{
   return xstring::format("http://127.0.0.1:%d%s", srv.Port(), path);
}

#define SETUP "set net:max-retries 1; set net:timeout 30; set cache:enable no; "

// Runs a script of mirror as a user would, and checks that no name in it has
// made a file here.
static void run_script(MockHttpServer &srv, const char *script)
{
   Lftp lftp("-f", script, ONE_FILE);
   CHECK(finish(srv, lftp));
   const char *const made[] = { "pwned", "pwned;" };
   for(size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++)
      CHECK(!exists(in_work(made[i])));
}

static bool has_line(const xstring &text, const char *line)
{
   xstring all, needle;
   all.vset("\n", text.get(), NULL);
   needle.vset("\n", line, "\n", NULL);
   return strstr(all, needle) != 0;
}

// Every line is a command of the script or a comment.
static bool commands_and_comments(const xstring &text)
{
   const char *p = text.get();
   while(*p) {
      if(*p != '#' && strncmp(p, "get ", 4) && strncmp(p, "mkdir ", 6)) {
         fprintf(stderr, "neither a command nor a comment: %.200s\n", p);
         return false;
      }
      p = strchr(p, '\n');
      if(!p)
         return false;   // no line may be left unfinished
      p++;
   }
   return true;
}

// The URL of the session keeps the path of a Location header as it is, and a
// line of the script which holds that URL has to quote it.
#define EVIL_DIR "/x;!touch${IFS}pwned;"

static void test_redirect_scan_all_first()
{
   new_case("redirect-scan");
   make_dir(in_work("src"));
   make_dir(in_work("src/sub"));
   make_file(in_work("src/sub/f"));

   MockHttpServer srv;
   srv.tree.AddDir(EVIL_DIR);
   srv.AddRedirect("/dav/", 302, EVIL_DIR "/");

   xstring cmd;
   cmd.vset(SETUP "mirror -R --scan-all-first --script=script src/ ", server_url(srv, "/dav/"), NULL);
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(lftp.Succeeded());

   xstring script;
   read_file(in_work("script"), script);
   xstring want;
   want.vset("mkdir \"", server_url(srv, EVIL_DIR "/sub"), "\"", NULL);
   const bool quoted = has_line(script, want);
   CHECK(quoted);
   if(!quoted)
      fprintf(stderr, "%s", script.get());
   run_script(srv, "script");
   CHECK(srv.tree.Has(EVIL_DIR "/sub"));   // the quoted URL names the directory
}

// The same for the directory made when its source cannot be entered. The URL
// is raw there only for a relative target below a session which was redirected.
static void test_redirect_source_failed()
{
   new_case("redirect-source");

   MockHttpServer srv;
   srv.tree.AddDir(EVIL_DIR);
   srv.tree.AddDir("/src/sub");
   srv.AddRedirect("/dav/", 302, EVIL_DIR "/");
   srv.Fail("/src/sub", 403);

   xstring cmd;
   cmd.vset(SETUP "open ", server_url(srv, "/dav/"), "; mirror -R --depth-first --script=script ",
            server_url(srv, "/src/"), " tree", NULL);
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));

   xstring script;
   read_file(in_work("script"), script);
   xstring want;
   want.vset("mkdir \"", server_url(srv, EVIL_DIR "/tree/sub"), "\"", NULL);
   const bool quoted = has_line(script, want);
   CHECK(quoted);
   if(!quoted)
      fprintf(stderr, "%s", script.get());
   run_script(srv, "script");
}

// The script on a file is fully buffered. A message on standard error, which
// is the same file, must not get into the middle of a line.
static void test_buffered_script()
{
   new_case("buffered");

   MockHttpServer srv;
   for(int i = 0; i < 150; i++)   // far more than the buffer of stdio
      srv.tree.AddFile(xstring::format("/big/f%03d-%060d", i, 0), "data");
   srv.tree.AddDir("/big/x;!touch pwned #");
   srv.Fail("/big/x;!touch pwned #", 403);

   xstring cmd;
   cmd.vset(SETUP "mirror --script=- ", server_url(srv, "/big/"), " tree", NULL);
   Lftp lftp("-c", cmd, ONE_FILE);
   CHECK(finish(srv, lftp));

   xstring script;
   read_file(in_work("out"), script);
   CHECK(script.length() > 16 * 1024);
   CHECK(strstr(script, "\n# mirror: ") != 0);
   CHECK(commands_and_comments(script));
   CHECK(rename(in_work("out"), in_work("script")) == 0);
   run_script(srv, "script");
}

// An error of mirror clears the status line first.
static void test_status_line()
{
   new_case("status-line");

   MockHttpServer srv;
   srv.tree.AddDir("/tty/d");
   srv.Fail("/tty/d", 403);
   srv.HoldMethod("HEAD /tty/d");

   xstring cmd;
   cmd.vset(SETUP "set cmd:status-interval 0.02; mirror ", server_url(srv, "/tty/"), " tree", NULL);
   Lftp lftp("-c", cmd, TERMINAL);
   CHECK(serve_until(srv, lftp, [&] {
      return srv.Saw("HEAD /tty/d") && strstr(lftp.screen, "[Waiting for response") != 0;
   }));
   srv.Release();
   CHECK(finish(srv, lftp));

   const char *message = strstr(lftp.screen, "mirror: Access failed");
   CHECK(message != 0);
   if(message) {
      const char *p = message - 1;
      int spaces = 0;
      CHECK(p > lftp.screen.get() && *p == '\r');
      while(--p > lftp.screen.get() && *p == ' ')
         spaces++;
      CHECK(spaces >= 20 && *p == '\r');
   }
}

// "jobs" shows the names of a mirror which waits for the server.
#define ESC_NAME "a\033[7m"

static void jobs_while_held(MockHttpServer &srv, const char *mirror, const char *held, const char *want)
{
   srv.HoldMethod(held);
   xstring cmd;
   // a line each: "!" takes the whole line for the shell
   cmd.vset(SETUP, mirror, " &\n"
            "!while [ ! -e go ]; do sleep 0.02; done\n"
            "jobs -v\n"
            "!touch listed\n"
            "wait all\n", NULL);
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(serve_until(srv, lftp, [&] { return srv.Saw(held); }));
   make_file(in_work("go"));
   CHECK(serve_until(srv, lftp, [] { return exists(in_work("listed")); }));
   srv.Release();
   CHECK(finish(srv, lftp));

   xstring out;
   read_file(in_work("out"), out);
   const bool shown = strstr(out, want) != 0;
   CHECK(shown);
   if(!shown)
      fprintf(stderr, "%s---\n%s", out.get(), srv.log.get());
}

// held: a request of the upload of a directory, want: what "jobs" shows then
static void test_jobs_upload(const char *name, const char *held, const char *want)
{
   new_case(name);
   make_dir(in_work("src"));
   make_dir(in_work("src/" ESC_NAME));
   MockHttpServer srv;
   srv.tree.AddDir("/dav");
   xstring mirror;
   mirror.vset("mirror -R src/ ", server_url(srv, "/dav/"), NULL);
   jobs_while_held(srv, mirror, held, want);
}

// The listing of a directory below the source.
static void test_jobs_list()
{
   new_case("jobs-list");
   MockHttpServer srv;
   srv.tree.AddFile("/ctl/" ESC_NAME "/f", "data");
   xstring mirror;
   mirror.vset("mirror ", server_url(srv, "/ctl/"), " tree", NULL);
   jobs_while_held(srv, mirror, "GET /ctl/a", "\ta?[7m: ");
}

// ---- removal of directories -------------------------------------------------

// No waiting before a connection is made again.
#define RM_SETUP SETUP "set net:reconnect-interval-base 0; "

// Runs commands in the directory /pub/ of the server; true if lftp succeeded.
static bool in_pub(MockHttpServer &srv, const char *commands, const char *login = "", const char *settings = "")
{
   xstring cmd;
   cmd.setf(RM_SETUP "%sopen http://%s127.0.0.1:%d/pub/; %s", settings, login, srv.Port(), commands);
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   return lftp.Succeeded();
}

static bool said(const char *text)
{
   xstring err;
   read_file(in_work("err"), err);
   return strstr(err, text) != 0;
}

static void show_failure(const MockHttpServer &srv)
{
   xstring err;
   read_file(in_work("err"), err);
   fprintf(stderr, "--- %s: stderr\n%s--- requests\n%s---\n", case_name, err.get(), srv.log.get());
}

static bool mirror_move(MockHttpServer &srv, const char *options)
{
   xstring cmd;
   cmd.setf(RM_SETUP "mirror --Move %s http://127.0.0.1:%d/pub/src tree", options, srv.Port());
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   return lftp.Succeeded();
}

static void move_tree(MockHttpServer &srv)
{
   srv.tree.AddFile("/pub/src/a", "data");
   srv.tree.AddFile("/pub/src/dir/b", "data");
   srv.EnablePropfind();
}

// An empty source is removed, directory by directory.
static void test_move_all()
{
   new_case("move-all");
   MockHttpServer srv;
   move_tree(srv);
   CHECK(mirror_move(srv, ""));
   CHECK(!srv.tree.Has("/pub/src"));
   CHECK(exists(in_work("tree/a")) && exists(in_work("tree/dir/b")));
   CHECK(srv.Saw("DELETE /pub/src/dir/ ") && srv.Saw("DELETE /pub/src/ "));
}

static void test_move_excluded()
{
   new_case("move-excluded");
   MockHttpServer srv;
   move_tree(srv);
   srv.tree.AddFile("/pub/src/dir/keep.log", "kept");
   const bool ok = mirror_move(srv, "-X *.log");
   CHECK(srv.tree.Has("/pub/src/dir/keep.log"));
   CHECK(!ok && said("directory not empty"));
   CHECK(!srv.tree.Has("/pub/src/a") && !srv.tree.Has("/pub/src/dir/b"));   // mirror went on
   CHECK(!srv.Saw("DELETE /pub/src/dir/ ") && !srv.Saw("DELETE /pub/src/ "));
}

static void test_move_failed_transfer()
{
   new_case("move-failed");
   MockHttpServer srv;
   move_tree(srv);
   srv.tree.AddFile("/pub/src/dir/bad", "kept");
   srv.Fail("/pub/src/dir/bad", 403);
   CHECK(!mirror_move(srv, ""));
   CHECK(srv.tree.Has("/pub/src/dir/bad"));
   CHECK(!srv.tree.Has("/pub/src/dir/b"));
}

// The listing which mirror used does not show the file, as one made after it.
static void test_move_hidden()
{
   new_case("move-hidden");
   MockHttpServer srv;
   move_tree(srv);
   srv.tree.AddFile("/pub/src/dir/unseen", "kept");
   srv.HideFromIndex("/pub/src/dir/unseen");
   const bool ok = mirror_move(srv, "");
   CHECK(srv.tree.Has("/pub/src/dir/unseen"));
   CHECK(!ok && said("directory not empty"));
}

static void test_rmdir()
{
   new_case("rmdir");
   MockHttpServer srv;
   srv.tree.AddFile("/pub/full/f", "kept");
   srv.tree.AddDir("/pub/empty");
   srv.tree.AddDir("/pub/empty2");
   srv.EnablePropfind();
   const bool ok = in_pub(srv, "rmdir empty full empty2");
   CHECK(srv.tree.Has("/pub/full/f"));
   CHECK(!ok && said("directory not empty"));
   CHECK(!srv.tree.Has("/pub/empty") && !srv.tree.Has("/pub/empty2"));
   CHECK(!srv.Saw("DELETE /pub/full"));
   // every DELETE has a question of its own, and no answer comes from a cache
   CHECK(srv.Count("PROPFIND /pub/") == 3 && srv.Count("DELETE /pub/") == 2);
   CHECK(srv.Count("\r\nDepth: 1\r\n") == 3 && srv.Count("\r\nCache-Control: no-cache\r\n") == 3);

   CHECK(!in_pub(srv, "rmdir gone") && said("404 Not Found"));
}

// Names which are written otherwise in a request and in an answer.
static void test_rmdir_names()
{
   new_case("rmdir-names");
   MockHttpServer srv;
   static const char *const names[] = { "sp ace", "per%cent", "q?#&=+", "\xc3\xa9", "sub/~x", "~bob", "empty" };
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
      srv.tree.AddDir(xstring::format("/pub/%s", names[i]));
   srv.EnablePropfind();
   const bool ok = in_pub(srv, "rmdir 'sp ace' per%cent 'q?#&=+' \xc3\xa9 sub/~x ./~bob empty/");
   CHECK(ok);
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
      CHECK(!srv.tree.Has(xstring::format("/pub/%s", names[i])));
   if(!ok)
      show_failure(srv);
}

// The answer is as of now whatever the settings say, and listings stay as they are.
static void test_rmdir_settings()
{
   new_case("rmdir-settings");
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   srv.tree.AddFile("/pub/full/f", "kept");
   srv.EnablePropfind();
   CHECK(!in_pub(srv, "rmdir empty full", "", "set http:use-propfind no; set http:cache-control max-age=3600; "));
   CHECK(!srv.tree.Has("/pub/empty") && srv.tree.Has("/pub/full/f"));
   CHECK(srv.Count("\r\nCache-Control: no-cache,max-age=3600\r\n") == 2);
}

static void test_rm_r()
{
   new_case("rm-r");
   MockHttpServer srv;
   srv.tree.AddFile("/pub/t/a", "data");
   srv.tree.AddFile("/pub/t/s/b", "data");
   srv.tree.AddFile("/pub/t/s/deep/c", "data");
   srv.tree.AddDir("/pub/t/s/empty");
   srv.EnablePropfind();
   const bool ok = in_pub(srv, "rm -r t");
   CHECK(ok && !srv.tree.Has("/pub/t"));
   if(!ok)
      show_failure(srv);
}

static void test_rm_r_hidden()
{
   new_case("rm-r-hidden");
   MockHttpServer srv;
   srv.tree.AddFile("/pub/t/a", "data");
   srv.tree.AddFile("/pub/t/s/unseen", "kept");
   srv.HideFromIndex("/pub/t/s/unseen");
   srv.EnablePropfind();
   const bool ok = in_pub(srv, "rm -r t");
   CHECK(srv.tree.Has("/pub/t/s/unseen"));
   CHECK(!ok && said("directory not empty"));
   CHECK(!srv.tree.Has("/pub/t/a"));
}

static void test_mirror_reverse()
{
   new_case("mirror-reverse");
   make_dir(in_work("src"));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/dst/full/f", "kept");
   srv.tree.AddDir("/pub/dst/empty");
   srv.EnablePropfind();
   xstring cmd;
   cmd.vset(RM_SETUP "mirror -R -e --recursion=never src/ ", server_url(srv, "/pub/dst"), NULL);
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(srv.tree.Has("/pub/dst/full/f"));
   CHECK(!lftp.Succeeded() && said("directory not empty"));
   CHECK(!srv.tree.Has("/pub/dst/empty"));
}

// ---- answers to the question ------------------------------------------------

#define COLLECTION \
   "<D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop>" \
   "<D:status>HTTP/1.1 200 OK</D:status></D:propstat>"
#define A_FILE \
   "<D:propstat><D:prop><D:resourcetype/></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>"
#define RESPONSE(href, rest) "<D:response><D:href>" href "</D:href>" rest "</D:response>\n"
#define SELF RESPONSE("/pub/empty/", COLLECTION)
#define DOCUMENT(responses) \
   "<?xml version=\"1.0\"?>\n<D:multistatus xmlns:D=\"DAV:\">\n" responses "</D:multistatus>\n"

// An answer of this status with this body. extra: added to Content-Length.
static void make_reply(xstring &out, const char *status, const char *body, size_t len, int extra = 0,
                       const char *headers = "")
{
   out.setf("HTTP/1.1 %s\r\nContent-Type: text/xml\r\n%sContent-Length: %d\r\n\r\n", status, headers,
            static_cast<int>(len) + extra);
   out.append(body, len);
}

static void make_207(xstring &out, const char *body)
{
   make_reply(out, "207 Multi-Status", body, strlen(body));
}

// A chunked answer, cut: 0 complete, 1 without the last chunk, 2 in a chunk,
// 3 without the empty line after the last chunk.
static void make_chunked(xstring &out, const char *body, int cut)
{
   const size_t len = strlen(body);
   out.setf("HTTP/1.1 207 Multi-Status\r\nContent-Type: text/xml\r\nTransfer-Encoding: chunked\r\n\r\n%x\r\n",
            static_cast<unsigned>(len));
   out.append(body, cut == 2 ? len - 5 : len);
   if(cut == 2)
      return;
   out.append("\r\n");
   if(cut == 1)
      return;
   out.append(cut == 3 ? "0\r\n" : "0\r\n\r\n");
}

static void append_le32(xstring &out, unsigned long v)
{
   for(int i = 0; i < 4; i++)
      out.append(static_cast<char>((v >> (8 * i)) & 0xFF));
}

// A gzip stream which stores the text as it is.
static void gzip_stored(const char *text, xstring &out)
{
   const size_t len = strlen(text);
   unsigned long crc = 0xFFFFFFFFUL;
   for(size_t i = 0; i < len; i++) {
      crc ^= static_cast<unsigned char>(text[i]);
      for(int b = 0; b < 8; b++)
         crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1)));
   }
   static const char head[] = { '\x1f', '\x8b', 8, 0, 0, 0, 0, 0, 0, 3, 1 };
   out.nset(head, sizeof(head));
   out.append(static_cast<char>(len & 0xFF));
   out.append(static_cast<char>(len >> 8));
   out.append(static_cast<char>(~len & 0xFF));
   out.append(static_cast<char>((~len >> 8) & 0xFF));
   out.append(text, len);
   append_le32(out, crc ^ 0xFFFFFFFFUL);
   append_le32(out, static_cast<unsigned long>(len));
}

// "rmdir empty" with this answer. why: what is said when the directory stays,
// 0: it is removed. The directory is empty, so that only the answer counts.
static void answered(const char *name, const xstring &reply, bool then_close, const char *why)
{
   new_case(name);
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   srv.tree.AddFile("/pub/other", "data");
   srv.SetPropfindReply(reply, then_close);
   const bool ok = in_pub(srv, "rmdir empty");
   const int before = failures;
   if(why) {
      CHECK(!ok && said(why));
      CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/empty"));
      CHECK(srv.Count("PROPFIND ") == 1);   // the answer is not asked for again
   } else {
      CHECK(ok && !srv.tree.Has("/pub/empty"));
   }
   if(failures != before)
      show_failure(srv);
}

// The error names the directory, also when its words happen to contain the name.
static void test_rmdir_says_which()
{
   new_case("rmdir-which");
   MockHttpServer srv;
   static const char *const names[] = { "empty", "full", "dir", "t" };
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
      srv.tree.AddFile(xstring::format("/pub/%s/f", names[i]), "kept");
   srv.EnablePropfind();
   CHECK(!in_pub(srv, "rmdir empty full dir t"));
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
      CHECK(said(xstring::format("directory not empty (%s)", names[i])));

   xstring reply;
   make_reply(reply, "405 Method Not Allowed", "", 0);
   srv.SetPropfindReply(reply);
   CHECK(!in_pub(srv, "rmdir t") && said("405 Method Not Allowed (t)"));
   make_207(reply, "");
   srv.SetPropfindReply(reply);
   CHECK(!in_pub(srv, "rmdir the") && said("whether the directory is empty (the)"));
}

#define NOT_EMPTY "directory not empty"
#define UNTOLD "does not tell whether the directory is empty"

static void test_refused_answers()
{
   struct { const char *name; const char *body; const char *why; } const documents[] = {
      { "a-file-in-it", DOCUMENT(SELF RESPONSE("/pub/empty/f", A_FILE)), NOT_EMPTY },
      { "its-name-in-it", DOCUMENT(SELF RESPONSE("/pub/empty/empty/", COLLECTION)), NOT_EMPTY },
      { "itself-twice", DOCUMENT(SELF SELF), NOT_EMPTY },
      { "only-its-name-in-it", DOCUMENT(RESPONSE("/pub/empty/empty/", COLLECTION)), UNTOLD },
      { "another", DOCUMENT(RESPONSE("/pub/other/", COLLECTION)), UNTOLD },
      { "a-relative-name", DOCUMENT(RESPONSE("empty/", COLLECTION)), UNTOLD },
      { "no-response", DOCUMENT(""), UNTOLD },
      { "no-href", DOCUMENT(SELF "<D:response>" COLLECTION "</D:response>"), UNTOLD },
      { "empty-href", DOCUMENT(SELF "<D:response><D:href/>" A_FILE "</D:response>"), UNTOLD },
      // an entry without a name: the answer is not taken
      { "no-href-first", DOCUMENT("<D:response>" A_FILE "</D:response>" SELF), UNTOLD },
      { "two-hrefs", DOCUMENT("<D:response><D:href>/pub/empty/f</D:href><D:href>/pub/empty/</D:href>"
                              COLLECTION "</D:response>"), UNTOLD },
      { "failed-status", DOCUMENT(RESPONSE("/pub/empty/", "<D:status>HTTP/1.1 403 Forbidden</D:status>")), UNTOLD },
      { "a-file", DOCUMENT(RESPONSE("/pub/empty", A_FILE)), UNTOLD },
      { "collection-outside", DOCUMENT("<D:collection/>" RESPONSE("/pub/empty/", A_FILE)), UNTOLD },
      { "no-multistatus", "<?xml version=\"1.0\"?>\n<D:prop xmlns:D=\"DAV:\">" SELF "</D:prop>", UNTOLD },
      { "malformed", "<?xml version=\"1.0\"?>\n<D:multistatus xmlns:D=\"DAV:\">" SELF, UNTOLD },
      { "no-body", "", UNTOLD },
   };
   xstring reply;
   for(size_t i = 0; i < sizeof(documents) / sizeof(documents[0]); i++) {
      make_207(reply, documents[i].body);
      answered(documents[i].name, reply, false, documents[i].why);
   }

   const char *const good = DOCUMENT(SELF);
   const size_t len = strlen(good);
   make_reply(reply, "207 Multi-Status", good, len - 20, 20);
   answered("cut", reply, true, UNTOLD);
   make_reply(reply, "207 Multi-Status", good, len, 1);   // the XML is whole, the body is not
   answered("cut-whole-xml", reply, true, UNTOLD);
   make_chunked(reply, good, 1);
   answered("no-last-chunk", reply, true, UNTOLD);
   make_chunked(reply, good, 2);
   answered("cut-in-a-chunk", reply, true, UNTOLD);
   make_chunked(reply, good, 3);
   answered("cut-trailer", reply, true, UNTOLD);

   static const struct { const char *name; const char *status; } statuses[] = {
      { "status-200", "200 OK" }, { "status-204", "204 No Content" }, { "status-403", "403 Forbidden" },
      { "status-405", "405 Method Not Allowed" }, { "status-416", "416 Requested Range Not Satisfiable" },
      { "status-500", "500 Internal Server Error" }, { "status-501", "501 Not Implemented" },
   };
   for(size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); i++) {
      const bool no_body = !strncmp(statuses[i].status, "204", 3);
      make_reply(reply, statuses[i].status, good, no_body ? 0 : len);
      answered(statuses[i].name, reply, false, UNTOLD);
   }
   make_reply(reply, "301 Moved Permanently", "", 0, 0, "Location: /pub/other/\r\n");
   answered("redirect", reply, false, UNTOLD);
   make_reply(reply, "404 Not Found", "", 0);
   answered("not-found", reply, false, "404 Not Found");
}

// A passing fault: the question is asked again, within the count of tries.
static void test_question_unavailable()
{
   new_case("unavailable");
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   xstring reply;
   make_reply(reply, "503 Service Unavailable", "", 0);
   srv.SetPropfindReply(reply);
   CHECK(!in_pub(srv, "rmdir empty"));
   CHECK(said("max-retries exceeded"));
   CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/empty"));
   CHECK(srv.Count("PROPFIND ") == 2);
}

static void test_accepted_answers()
{
   const char *const good = DOCUMENT(SELF);
   xstring reply;
   make_207(reply, DOCUMENT(RESPONSE("/pub/empty", COLLECTION)));
   answered("no-slash", reply, false, 0);
   // a proxy often lets the server's inner name through
   make_207(reply, DOCUMENT(RESPONSE("https://inner.example:8443/pub/empty/", COLLECTION)));
   answered("absolute-href", reply, false, 0);
   make_207(reply, DOCUMENT(RESPONSE("/pub/%65mpty/", COLLECTION)));
   answered("encoded-href", reply, false, 0);
   make_chunked(reply, good, 0);
   answered("chunked", reply, false, 0);
   reply.setf("HTTP/1.1 207 Multi-Status\r\nContent-Type: text/xml\r\nConnection: close\r\n\r\n%s", good);
   answered("ended-by-close", reply, true, 0);

   xstring packed;
   gzip_stored(good, packed);
   make_reply(reply, "207 Multi-Status", packed, packed.length(), 0, "Content-Encoding: gzip\r\n");
   answered("gzip", reply, false, 0);
   // a truncated stream holds no whole document
   make_reply(reply, "207 Multi-Status", packed, packed.length() - 40, 0, "Content-Encoding: gzip\r\n");
   answered("gzip-cut", reply, false, UNTOLD);

   // the answer is XML, whatever the name of the directory says
   new_case("gzip-name");
   MockHttpServer srv;
   srv.tree.AddDir("/pub/x.tgz");
   gzip_stored(DOCUMENT(RESPONSE("/pub/x.tgz/", COLLECTION)), packed);
   make_reply(reply, "207 Multi-Status", packed, packed.length(), 0, "Content-Encoding: gzip\r\n");
   srv.SetPropfindReply(reply);
   CHECK(in_pub(srv, "rmdir x.tgz") && !srv.tree.Has("/pub/x.tgz"));
}

// A server without PROPFIND: nothing says that a directory is empty.
static void test_no_propfind()
{
   new_case("no-propfind");
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   CHECK(!in_pub(srv, "rmdir empty", "", "set http:use-propfind yes; "));
   CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/empty"));
   CHECK(said(UNTOLD));
}

// Through a proxy the request names the whole URL, the answer often a path.
static void test_proxy()
{
   new_case("proxy");
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   srv.tree.AddFile("/pub/full/f", "kept");
   srv.EnablePropfind();
   xstring cmd;
   cmd.setf(RM_SETUP "set http:proxy http://127.0.0.1:%d; open http://web.invalid/pub/; rmdir empty full", srv.Port());
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(!lftp.Succeeded() && said(NOT_EMPTY));
   CHECK(!srv.tree.Has("/pub/empty") && srv.tree.Has("/pub/full/f"));
   CHECK(srv.Saw("PROPFIND http://web.invalid/pub/empty/ "));
}

// hftp: the request goes to an FTP proxy, which knows no PROPFIND.
static void test_hftp()
{
   new_case("hftp");
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   xstring cmd;
   cmd.setf(RM_SETUP "set hftp:proxy http://127.0.0.1:%d; open hftp://ftp.invalid/; rmdir pub/empty", srv.Port());
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(!lftp.Succeeded() && said(UNTOLD));
   CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/empty"));
}

// ---- the DELETE is sent again -----------------------------------------------

// The connection is lost after the DELETE; another client has added a file.
static void test_lost_delete()
{
   new_case("lost-delete");
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   srv.EnablePropfind();
   srv.LoseDeletes(1, "/pub/empty/new");
   const bool ok = in_pub(srv, "rmdir empty", "", "set net:max-retries 3; ");
   CHECK(srv.tree.Has("/pub/empty/new"));
   CHECK(!ok && said(NOT_EMPTY));
   CHECK(srv.Count("DELETE ") == 1 && srv.Count("PROPFIND ") == 2);
}

// A server which loses every DELETE: the tries have an end.
static void test_lost_delete_always(const char *name, bool close_each)
{
   new_case(name);
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   srv.EnablePropfind();
   srv.close_each = close_each;
   srv.LoseDeletes(1000);
   CHECK(!in_pub(srv, "rmdir empty", "", "set net:max-retries 3; "));
   CHECK(said("max-retries exceeded"));
   CHECK(srv.Count("DELETE ") >= 2 && srv.Count("DELETE ") <= 4);
}

// The server asks for a login on the DELETE: the question is asked again.
static void test_delete_auth(const char *name, bool appears, bool close_each)
{
   new_case(name);
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   srv.EnablePropfind();
   srv.close_each = close_each;
   srv.RequireAuthForDelete("u", "right", appears ? "/pub/empty/new" : 0);
   const bool ok = in_pub(srv, "rmdir empty", "u:right@", "set net:max-retries 3; ");
   if(appears) {
      CHECK(srv.tree.Has("/pub/empty/new"));
      CHECK(!ok && said(NOT_EMPTY));
   } else {
      CHECK(ok && !srv.tree.Has("/pub/empty"));
   }
   CHECK(srv.Count("PROPFIND ") == 2);
}

// A login is refused for good: it ends, and nothing is removed.
static void test_delete_auth_wrong()
{
   new_case("auth-wrong");
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   srv.EnablePropfind();
   srv.close_each = true;
   srv.RequireAuthForDelete("u", "right");
   CHECK(!in_pub(srv, "rmdir empty", "u:wrong@", "set net:max-retries 5; "));
   CHECK(said("401") && srv.tree.Has("/pub/empty"));
}

static void test_auth()
{
   new_case("auth");
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   srv.tree.AddFile("/pub/full/f", "kept");
   srv.EnablePropfind();
   srv.RequireAuth("u", "right");
   CHECK(!in_pub(srv, "rmdir empty full", "u:right@"));
   CHECK(!srv.tree.Has("/pub/empty") && srv.tree.Has("/pub/full/f") && said(NOT_EMPTY));
}

// A server which closes after every answer. The DELETE goes out at once: neither
// the wait before a new connection nor the count of tries holds it back.
static void test_close_each()
{
   new_case("close-each");
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   srv.tree.AddDir("/pub/empty2");
   srv.EnablePropfind();
   srv.close_each = true;
   CHECK(in_pub(srv, "rmdir empty empty2", "", "set net:reconnect-interval-base 1000; "));
   CHECK(!srv.tree.Has("/pub/empty") && !srv.tree.Has("/pub/empty2"));
   CHECK(srv.Count("PROPFIND ") == 2 && srv.Count("DELETE ") == 2);
}

// Two removals at once under net:connection-limit 1, with a server which closes
// after every answer. Both get there, and neither goes on asking.
static void test_one_connection(const char *name, const char *commands, int most)
{
   new_case(name);
   MockHttpServer srv;
   srv.tree.AddDir("/pub/empty");
   srv.tree.AddDir("/pub/empty2");
   srv.tree.AddFile("/pub/src/d1/a", "data");
   srv.tree.AddFile("/pub/src/d2/b", "data");
   srv.EnablePropfind();
   srv.close_each = true;
   xstring cmd;
   cmd.setf(RM_SETUP "set net:connection-limit 1; open http://127.0.0.1:%d/pub/; %s", srv.Port(), commands);
   Lftp lftp("-c", cmd, SEPARATE);
   const int before = failures;
   CHECK(serve_until(srv, lftp, [&] { return lftp.Ended() || srv.Count("PROPFIND ") > most; }));
   CHECK(lftp.Succeeded());
   CHECK(srv.Count("PROPFIND ") <= most);
   if(!strncmp(commands, "rmdir", 5))
      CHECK(!srv.tree.Has("/pub/empty") && !srv.tree.Has("/pub/empty2"));
   else
      CHECK(!srv.tree.Has("/pub/src"));
   if(failures != before)
      show_failure(srv);
}

// ---- rm: a DELETE goes only to what the server says is no collection -------

// A name for a case of a loop. The text stays until the next one.
static const char *looped(const char *what, int dav, int close_each)
{
   static xstring name;
   name.setf("%s-%s-%s", what, dav ? "dav" : "plain", close_each ? "close" : "keep");
   return name;
}

#define NOT_TOLD "does not tell whether this is a directory"
#define IS_DIR(name) "Access failed: is a directory (" name ")"

// Requests for /pub/`name` of this method.
static int sent(const MockHttpServer &srv, const char *method, const char *name)
{
   return srv.Count(xstring::format("%s /pub/%s HTTP/1.1", method, name));
}

static void rm_tree(MockHttpServer &srv, int dav, int close_each)
{
   srv.tree.AddFile("/pub/a", "data");
   srv.tree.AddFile("/pub/b1", "data");
   srv.tree.AddFile("/pub/b2", "data");
   srv.tree.AddFile("/pub/full/f", "kept");
   srv.tree.AddDir("/pub/empty");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = close_each;
}

static bool dirs_stay(const MockHttpServer &srv)
{
   return srv.tree.Has("/pub/full/f") && srv.tree.Has("/pub/empty") && !srv.Saw("DELETE /pub/full")
          && !srv.Saw("DELETE /pub/empty");
}

// A directory, full or empty, stays; a file goes. dav: a server with PROPFIND,
// else one which answers it with 405 and takes a DELETE all the same.
static void test_rm_plain(int dav, int close_each)
{
   new_case(looped("rm", dav, close_each));
   MockHttpServer srv;
   rm_tree(srv, dav, close_each);
   const int before = failures;

   CHECK(!in_pub(srv, "rm full") && said(IS_DIR("full")));
   CHECK(!in_pub(srv, "rm empty") && said(IS_DIR("empty")));
   // a name which ends in "/" brings no redirect from a server without PROPFIND
   CHECK(!in_pub(srv, "rm full/") && said(dav ? IS_DIR("full/") : NOT_TOLD ": 405"));
   CHECK(!in_pub(srv, "rm empty/") && said(dav ? "is a directory" : NOT_TOLD));
   CHECK(!in_pub(srv, "rm .") && said(dav ? "is a directory" : NOT_TOLD));
   CHECK(!in_pub(srv, "rm full/.") && !srv.Saw("DELETE "));
   CHECK(dirs_stay(srv));
   if(!dav)
      CHECK(!srv.Saw("HEAD /pub/full/ ") && !srv.Saw("HEAD /pub/full/. "));

   srv.log.set("");
   CHECK(in_pub(srv, "rm a") && !srv.tree.Has("/pub/a"));
   // the requests for a file, each of them for exactly the name that is removed
   CHECK(sent(srv, "PROPFIND", "a") == 1 && sent(srv, "DELETE", "a") == 1);
   CHECK(sent(srv, "HEAD", "a") == (dav ? 0 : 1));
   CHECK(srv.Count("\r\nDepth: 0\r\n") == 2);   // the question and the DELETE
   CHECK(srv.Count("\r\nCache-Control: no-cache\r\n") == (dav ? 1 : 2));

   CHECK(!in_pub(srv, "mrm full empty b1") && said(IS_DIR("full")) && said(IS_DIR("empty")));
   CHECK(!srv.tree.Has("/pub/b1") && dirs_stay(srv));
   CHECK(in_pub(srv, "mrm *") && !srv.tree.Has("/pub/b2"));   // files only
   CHECK(dirs_stay(srv));

   CHECK(!in_pub(srv, "rm gone") && said("404 Not Found (gone)"));
   CHECK(!srv.Saw("DELETE /pub/gone"));
   if(failures != before)
      show_failure(srv);
}

// The index lists a directory as a file: rm -r does not walk into it.
static void test_rm_r_index_lies(int dav, int close_each)
{
   new_case(looped("rm-r-index", dav, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/t/a", "data");
   srv.tree.AddFile("/pub/t/d/keep", "kept");
   srv.tree.AddFile("/pub/t/s/b", "data");
   srv.ListWithoutSlash("/pub/t/d");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = close_each;
   const int before = failures;
   const bool ok = in_pub(srv, "rm -r t");
   CHECK(srv.tree.Has("/pub/t/d/keep"));
   CHECK(!ok && said(IS_DIR("d")));
   CHECK(!srv.tree.Has("/pub/t/a") && !srv.tree.Has("/pub/t/s/b"));
   if(failures != before)
      show_failure(srv);
}

// mirror asks for each entry with a HEAD, which a redirection tells that it is a
// directory. This server answers as for a file (it redirects a GET all the same).
static void claim_file(MockHttpServer &srv, const char *path)
{
   xstring reply;
   reply.set("HTTP/1.1 200 OK\r\nContent-Length: 4\r\nLast-Modified: Wed, 01 Jan 2020 00:00:00 GMT\r\n\r\n");
   srv.SetHeadReply(path, reply);
   srv.ListWithoutSlash(path);
}

// mirror removes what it has taken for a file and transferred. The download is
// redirected to "d/", which is removed afterwards: by its form a directory, also
// for a server without PROPFIND.
static void test_move_index_lies(const char *options, int dav, int close_each)
{
   static xstring what;
   what.setf("%s%s", "moved-index", options);
   new_case(looped(what, dav, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/src/a", "data");
   srv.tree.AddFile("/pub/src/d/keep", "kept");
   claim_file(srv, "/pub/src/d");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = close_each;
   xstring cmd;
   cmd.setf(RM_SETUP "mirror --no-perms %s http://127.0.0.1:%d/pub/src tree", options, srv.Port());
   const int before = failures;
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(srv.tree.Has("/pub/src/d/keep"));
   CHECK(!lftp.Succeeded() && said("could not remove the source"));
   CHECK(!srv.tree.Has("/pub/src/a") && exists(in_work("tree/a")));   // mirror went on
   if(failures != before)
      show_failure(srv);
}

// mirror -R -e removes what the source does not have, here as a file. (Without
// PROPFIND a server which claims this has nothing left to tell the truth with.)
static void test_mirror_e_index_lies(int close_each)
{
   new_case(looped("mirror-e-index", 1, close_each));
   make_dir(in_work("src"));
   make_file(in_work("src/new"));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/dst/d/keep", "kept");
   srv.tree.AddFile("/pub/dst/old", "data");
   claim_file(srv, "/pub/dst/d");
   srv.EnablePropfind();
   srv.close_each = close_each;
   srv.allow_put = true;
   xstring cmd;
   cmd.vset(RM_SETUP "mirror -R -e src/ ", server_url(srv, "/pub/dst"), NULL);
   const int before = failures;
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(srv.tree.Has("/pub/dst/d/keep"));
   CHECK(!lftp.Succeeded() && said("is a directory"));
   CHECK(!srv.tree.Has("/pub/dst/old") && srv.tree.Has("/pub/dst/new"));
   if(failures != before)
      show_failure(srv);
}

#define EMPTY_REPLY(status, headers) "HTTP/1.1 " status "\r\n" headers "Content-Length: 0\r\n\r\n"

// get -E: the download stands, a source which is not removed is an error.
static void test_get_E(int dav, int close_each)
{
   new_case(looped("get-E", dav, close_each));
   MockHttpServer srv;
   rm_tree(srv, dav, close_each);
   const int before = failures;
   CHECK(!in_pub(srv, "get -E full -o listing") && said("is a directory"));
   CHECK(said("could not remove the source"));
   CHECK(srv.tree.Has("/pub/full/f") && exists(in_work("listing")));
   CHECK(in_pub(srv, "get -E a") && exists(in_work("a")) && !srv.tree.Has("/pub/a"));

   // nothing is put back over the download, such as the backup of an older file
   make_file(in_work("b1"));
   xstring reply;
   reply.set("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n");
   srv.SetPropfind0Reply(reply, false, "/pub/b1");
   srv.tree.Find("/pub/b1")->content.set("new text");
   CHECK(!in_pub(srv, "get -E b1", "", "set xfer:clobber yes; set xfer:make-backup yes; set xfer:keep-backup no; "));
   CHECK(said("could not remove the source") && said("403 Forbidden"));
   CHECK(srv.tree.Has("/pub/b1"));
   xstring got;
   read_file(in_work("b1"), got);
   CHECK(got.eq("new text"));
   // one of several: the others are done
   make_dir(in_work("several"));
   CHECK(!in_pub(srv, "mget -E -O several b1 b2"));
   CHECK(srv.tree.Has("/pub/b1") && !srv.tree.Has("/pub/b2"));
   CHECK(exists(in_work("several/b1")) && exists(in_work("several/b2")));
   if(failures != before)
      show_failure(srv);
}

// The DELETE is carried out and its reply is lost: the retry finds nothing. For
// the source of a transfer that means that it is removed.
static void test_get_E_lost_reply(int dav, int close_each)
{
   new_case(looped("get-E-lost", dav, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.tree.AddFile("/pub/b", "data");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = close_each;
   const int before = failures;
   srv.LoseDoneDeletes(1, "/pub/a");
   CHECK(in_pub(srv, "get -E a", "", "set net:max-retries 3; "));
   CHECK(exists(in_work("a")) && !srv.tree.Has("/pub/a") && sent(srv, "DELETE", "a") == 1);
   CHECK(!said("remove") && !said("404"));
   // a plain rm of what is gone says so, unless -f is given
   srv.LoseDoneDeletes(1, "/pub/b");
   CHECK(!in_pub(srv, "rm b", "", "set net:max-retries 3; ") && said("404 Not Found (b)"));
   CHECK(!srv.tree.Has("/pub/b"));
   srv.tree.AddFile("/pub/c", "data");
   srv.LoseDoneDeletes(1, "/pub/c");
   CHECK(in_pub(srv, "rm -f c", "", "set net:max-retries 3; ") && !srv.tree.Has("/pub/c"));
   if(failures != before)
      show_failure(srv);
}

static void test_move_lost_reply(int close_each)
{
   new_case(looped("move-lost", 1, close_each));
   MockHttpServer srv;
   move_tree(srv);
   srv.close_each = close_each;
   srv.LoseDoneDeletes(1, "/pub/src/a");
   const int before = failures;
   xstring cmd;
   cmd.setf(RM_SETUP "set net:max-retries 3; mirror --Move http://127.0.0.1:%d/pub/src tree", srv.Port());
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(lftp.Succeeded() && !said("remove the source"));
   CHECK(!srv.tree.Has("/pub/src") && exists(in_work("tree/a")) && exists(in_work("tree/dir/b")));
   if(failures != before)
      show_failure(srv);
}

// A proxy which has no copy of the answer says 504: that is no "not found".
static void test_get_E_only_if_cached(int close_each)
{
   new_case(looped("get-E-504", 1, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.EnablePropfind();
   srv.close_each = close_each;
   xstring reply;
   reply.set("HTTP/1.1 504 Gateway Timeout\r\nContent-Length: 0\r\n\r\n");
   srv.SetPropfind0Reply(reply, false, "/pub/a");
   const int before = failures;
   CHECK(!in_pub(srv, "get -E a", "", "set http:cache-control only-if-cached; "));
   CHECK(said("could not remove the source") && said("only-if-cached"));
   CHECK(srv.tree.Has("/pub/a") && !srv.Saw("DELETE ") && exists(in_work("a")));
   if(failures != before)
      show_failure(srv);
}

// ---- "not found" and a source which is still there ---------------------------

// get -E of /pub/a, into the local file a, where a 404 comes and a stays on the
// server: that is told, and the command fails.
static void kept_source(MockHttpServer &srv, const char *command, const char *login, int deletes)
{
   const int before = failures;
   CHECK(!in_pub(srv, command, login, "set net:max-retries 3; "));
   CHECK(said("could not remove the source") && said("404"));
   CHECK(srv.tree.Has("/pub/a") && exists(in_work("a")));
   CHECK(srv.Count("DELETE ") == deletes);
   if(failures != before)
      show_failure(srv);
}

// The removal names no query: it asks for "a%3Fid=5", which is not there.
static void test_get_E_query(int dav, int close_each)
{
   new_case(looped("get-E-query", dav, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = close_each;
   xstring cmd;
   cmd.setf("get -E \"http://127.0.0.1:%d/pub/a?id=5\" -o a", srv.Port());
   kept_source(srv, cmd, "", 0);
   CHECK(srv.Saw("GET /pub/a?id=5 "));
}

// A server whose PROPFIND says 404 while GET works.
static void test_get_E_propfind_404(int close_each)
{
   new_case(looped("get-E-propfind-404", 1, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.EnablePropfind();
   srv.close_each = close_each;
   xstring reply;
   reply.set(EMPTY_REPLY("404 Not Found", ""));
   srv.SetPropfind0Reply(reply, false, "/pub/a");
   kept_source(srv, "get -E a", "", 0);
}

// The DELETE itself says 404, right after the question has found the file.
static void test_get_E_delete_404(int dav, int close_each)
{
   new_case(looped("get-E-delete-404", dav, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = close_each;
   srv.SetDeleteReply(EMPTY_REPLY("404 Not Found", ""));
   kept_source(srv, "get -E a", "", 1);
}

// A DELETE which the server has said it did not carry out is no lost reply.
static void test_get_E_delete_refused(const char *name, const char *reply, const char *login, int close_each)
{
   new_case(looped(name, 1, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.EnablePropfind();
   srv.close_each = close_each;
   srv.SetDeleteReply(reply, true);
   kept_source(srv, "get -E a", login, 1);
}

// A gateway which loses the server's reply says so: that is a lost reply.
static void test_get_E_gateway(const char *name, const char *reply, int close_each)
{
   new_case(looped(name, 1, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.EnablePropfind();
   srv.close_each = close_each;
   srv.LoseDoneDeletes(1, "/pub/a", reply);
   const int before = failures;
   CHECK(in_pub(srv, "get -E a", "", "set net:max-retries 3; "));
   CHECK(exists(in_work("a")) && !srv.tree.Has("/pub/a") && !said("remove the source"));
   if(failures != before)
      show_failure(srv);
}

// Over FTP through an HTTP proxy a 404 can be the server's "permission denied":
// also after a lost reply it is told.
static void test_get_E_hftp(int close_each)
{
   new_case(looped("get-E-hftp", 0, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.close_each = close_each;
   srv.LoseDoneDeletes(1, "/pub/a");
   xstring cmd;
   cmd.setf(RM_SETUP "set net:max-retries 3; set hftp:use-type no; set hftp:proxy http://127.0.0.1:%d; open hftp://ftp.invalid/; get -E pub/a",
            srv.Port());
   const int before = failures;
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(!lftp.Succeeded() && said("could not remove the source") && said("404"));
   CHECK(exists(in_work("a")) && srv.Saw("DELETE ftp://ftp.invalid/pub/a HTTP/1.1"));
   if(failures != before)
      show_failure(srv);
}

// ---- the source of an upload is a local file --------------------------------

// The file has arrived and the local source cannot be removed: here a directory
// with something in it has taken its place. gone: it is not there any more, which
// is no error.
static void test_local_source(const char *name, bool mirror, bool gone)
{
   new_case(name);
   make_dir(in_work("src"));
   make_file(in_work("src/f"));
   MockHttpServer srv;
   srv.tree.AddDir("/pub/dst");
   srv.EnablePropfind();
   srv.allow_put = true;
   srv.SpoilOnPut(in_work("src/f"), gone);
   xstring cmd;
   if(mirror)
      cmd.vset(RM_SETUP "mirror -R --no-perms --Remove-source-files src/ ", server_url(srv, "/pub/dst"), NULL);
   else
      cmd.vset(RM_SETUP "open ", server_url(srv, "/pub/dst/"), "; put -E src/f", NULL);
   const int before = failures;
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(srv.tree.Has("/pub/dst/f"));
   if(gone) {
      CHECK(lftp.Succeeded() && !said("remove the source"));
   } else {
      CHECK(!lftp.Succeeded() && said("could not remove the source: Directory not empty"));
      CHECK(exists(in_work("src/f/kept")));
   }
   if(failures != before)
      show_failure(srv);
}

// ---- answers to the question of rm ------------------------------------------

#define FILE_SELF RESPONSE("/pub/f", A_FILE)
#define OK_STATUS "<D:status>HTTP/1.1 200 OK</D:status>"
// an answer for the file f with this in its resourcetype
#define TYPED(content) \
   DOCUMENT(RESPONSE("/pub/f", "<D:propstat><D:prop><D:resourcetype>" content "</D:resourcetype></D:prop>" \
      OK_STATUS "</D:propstat>"))

// "rm f" where the server answers the PROPFIND with this. why: what is said when
// the file stays, 0: it is removed. The name is a file, so only the answer counts.
static void rm_answered(const char *name, const xstring &reply, bool then_close, const char *why, bool close_each)
{
   new_case(looped(name, 1, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/f", "data");
   srv.close_each = close_each;
   srv.SetPropfind0Reply(reply, then_close);
   const bool ok = in_pub(srv, "rm f");
   const int before = failures;
   if(why) {
      CHECK(!ok && said(why));
      CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/f"));
      CHECK(srv.Count("PROPFIND ") == 1 && !srv.Saw("HEAD /pub/f "));
   } else {
      CHECK(ok && !srv.tree.Has("/pub/f"));
   }
   if(failures != before)
      show_failure(srv);
}

static void test_rm_refused_answers(bool close_each)
{
   struct { const char *name; const char *body; const char *why; } const documents[] = {
      { "r-collection", DOCUMENT(RESPONSE("/pub/f/", COLLECTION)), IS_DIR("f") },
      { "r-collection-no-slash", DOCUMENT(RESPONSE("/pub/f", COLLECTION)), IS_DIR("f") },
      { "r-collection-failed-type", DOCUMENT(RESPONSE("/pub/f",
           "<D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop>"
           "<D:status>HTTP/1.1 403 Forbidden</D:status></D:propstat>")), IS_DIR("f") },
      { "r-collection-elsewhere", DOCUMENT(RESPONSE("/pub/f", A_FILE "<D:collection/>")), IS_DIR("f") },
      { "r-twice", DOCUMENT(FILE_SELF FILE_SELF), NOT_TOLD },
      { "r-another-too", DOCUMENT(FILE_SELF RESPONSE("/pub/g", A_FILE)), NOT_TOLD },
      { "r-another", DOCUMENT(RESPONSE("/pub/g", A_FILE)), NOT_TOLD },
      { "r-slash-href", DOCUMENT(RESPONSE("/pub/f/", A_FILE)), NOT_TOLD },
      { "r-no-type", DOCUMENT(RESPONSE("/pub/f", "<D:propstat><D:prop><D:getcontentlength>4</D:getcontentlength>"
           "</D:prop>" OK_STATUS "</D:propstat>")), NOT_TOLD },
      { "r-type-404", DOCUMENT(RESPONSE("/pub/f", "<D:propstat><D:prop><D:resourcetype/></D:prop>"
           "<D:status>HTTP/1.1 404 Not Found</D:status></D:propstat>")), NOT_TOLD },
      { "r-type-both", DOCUMENT(RESPONSE("/pub/f", A_FILE "<D:propstat><D:prop><D:resourcetype/></D:prop>"
           "<D:status>HTTP/1.1 403 Forbidden</D:status></D:propstat>")), NOT_TOLD },
      { "r-type-no-status", DOCUMENT(RESPONSE("/pub/f",
           "<D:propstat><D:prop><D:resourcetype/></D:prop></D:propstat>")), NOT_TOLD },
      { "r-type-no-propstat", DOCUMENT(RESPONSE("/pub/f", "<D:resourcetype/>" OK_STATUS)), NOT_TOLD },
      { "r-failed-response", DOCUMENT(RESPONSE("/pub/f", A_FILE "<D:status>HTTP/1.1 403 Forbidden</D:status>")),
        NOT_TOLD },
      // a type which cannot be read may name a collection
      { "r-type-no-namespace", TYPED("<collection/>"), NOT_TOLD },
      { "r-type-other-case", TYPED("<D:Collection/>"), NOT_TOLD },
      { "r-type-other-namespace", TYPED("<x:collection xmlns:x=\"urn:x\"/>"), NOT_TOLD },
      { "r-type-unknown", TYPED(" <D:principal/> "), NOT_TOLD },
      { "r-type-text", TYPED("collection"), NOT_TOLD },
      { "r-type-cdata", TYPED("<![CDATA[collection]]>"), NOT_TOLD },
      { "r-type-text-deep", TYPED("<D:a><D:b>collection</D:b></D:a>"), NOT_TOLD },
      // whatever stands beside it, a collection is one
      { "r-collection-and-more", TYPED("<D:collection/><C:calendar xmlns:C=\"urn:ietf:params:xml:ns:caldav\"/>"),
        IS_DIR("f") },
      { "r-collection-among", TYPED("text<x/><D:collection/>more"), IS_DIR("f") },
      { "r-collection-deep", TYPED("<x><D:collection/></x>"), IS_DIR("f") },
      { "r-no-response", DOCUMENT(""), NOT_TOLD },
      { "r-no-href", DOCUMENT("<D:response>" A_FILE "</D:response>"), NOT_TOLD },
      { "r-no-href-first", DOCUMENT("<D:response>" A_FILE "</D:response>" FILE_SELF), NOT_TOLD },
      { "r-no-multistatus", "<?xml version=\"1.0\"?>\n<D:prop xmlns:D=\"DAV:\">" FILE_SELF "</D:prop>", NOT_TOLD },
      { "r-malformed", "<?xml version=\"1.0\"?>\n<D:multistatus xmlns:D=\"DAV:\">" FILE_SELF, NOT_TOLD },
      { "r-no-body", "", NOT_TOLD },
   };
   xstring reply;
   for(size_t i = 0; i < sizeof(documents) / sizeof(documents[0]); i++) {
      make_207(reply, documents[i].body);
      rm_answered(documents[i].name, reply, false, documents[i].why, close_each);
   }

   const char *const good = DOCUMENT(FILE_SELF);
   const size_t len = strlen(good);
   make_reply(reply, "207 Multi-Status", good, len - 20, 20);
   rm_answered("r-cut", reply, true, NOT_TOLD, close_each);
   make_reply(reply, "207 Multi-Status", good, len, 1);
   rm_answered("r-cut-whole-xml", reply, true, NOT_TOLD, close_each);
   make_chunked(reply, good, 1);
   rm_answered("r-no-last-chunk", reply, true, NOT_TOLD, close_each);
   make_chunked(reply, good, 2);
   rm_answered("r-cut-in-a-chunk", reply, true, NOT_TOLD, close_each);
   make_chunked(reply, good, 3);
   rm_answered("r-cut-trailer", reply, true, NOT_TOLD, close_each);

   static const struct { const char *name; const char *status; } statuses[] = {
      { "r-200", "200 OK" }, { "r-204", "204 No Content" }, { "r-400", "400 Bad Request" },
      { "r-403", "403 Forbidden" }, { "r-416", "416 Requested Range Not Satisfiable" },
      { "r-500", "500 Internal Server Error" },
   };
   for(size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); i++) {
      const bool no_body = !strncmp(statuses[i].status, "204", 3);
      make_reply(reply, statuses[i].status, good, no_body ? 0 : len);
      rm_answered(statuses[i].name, reply, false, NOT_TOLD, close_each);
   }
   make_reply(reply, "301 Moved Permanently", "", 0, 0, "Location: /pub/other/\r\n");
   rm_answered("r-redirect", reply, false, NOT_TOLD, close_each);
   make_reply(reply, "301 Moved Permanently", "", 0, 0, "Location: /pub/f/\r\n");
   rm_answered("r-redirect-slash", reply, false, IS_DIR("f"), close_each);
   make_reply(reply, "404 Not Found", "", 0);
   rm_answered("r-not-found", reply, false, "404 Not Found (f)", close_each);
   make_reply(reply, "410 Gone", "", 0);
   rm_answered("r-gone", reply, false, "410 Gone (f)", close_each);

   // a server which shows that it has WebDAV: a HEAD is not enough there
   static const struct { const char *name; const char *status; const char *header; } webdav[] = {
      { "r-405-dav", "405 Method Not Allowed", "DAV: 1,2\r\n" },
      { "r-405-allow", "405 Method Not Allowed", "Allow: OPTIONS, GET, PROPFIND\r\n" },
      { "r-501-dav", "501 Not Implemented", "Dav: 1\r\n" },
   };
   for(size_t i = 0; i < sizeof(webdav) / sizeof(webdav[0]); i++) {
      make_reply(reply, webdav[i].status, "no", 2, 0, webdav[i].header);
      rm_answered(webdav[i].name, reply, false, NOT_TOLD, close_each);
   }
}

static void test_rm_accepted_answers(bool close_each)
{
   const char *const good = DOCUMENT(FILE_SELF);
   xstring reply;
   make_207(reply, good);
   rm_answered("a-plain", reply, false, 0, close_each);
   make_207(reply, DOCUMENT(RESPONSE("https://inner.example:8443/pub/f", A_FILE)));
   rm_answered("a-absolute-href", reply, false, 0, close_each);
   make_207(reply, DOCUMENT(RESPONSE("/pub/%66", A_FILE)));
   rm_answered("a-encoded-href", reply, false, 0, close_each);
   make_207(reply, DOCUMENT(RESPONSE("/pub/f",
      "<D:propstat>" OK_STATUS "<D:prop><D:resourcetype>\n </D:resourcetype></D:prop></D:propstat>"
      "<D:propstat><D:prop><D:quota/></D:prop><D:status>HTTP/1.1 404 Not Found</D:status></D:propstat>")));
   rm_answered("a-status-first", reply, false, 0, close_each);
   make_207(reply, TYPED(" \r\n\t <!-- none --> "));
   rm_answered("a-blank-type", reply, false, 0, close_each);
   // only the type is read so strictly
   make_207(reply, DOCUMENT(RESPONSE("/pub/f", A_FILE "<D:propstat><D:prop><D:lockdiscovery><D:x>text</D:x>"
      "</D:lockdiscovery><D:getcontenttype>text/plain</D:getcontenttype></D:prop>" OK_STATUS "</D:propstat>")));
   rm_answered("a-other-properties", reply, false, 0, close_each);
   make_chunked(reply, good, 0);
   rm_answered("a-chunked", reply, false, 0, close_each);
   reply.setf("HTTP/1.1 207 Multi-Status\r\nContent-Type: text/xml\r\nConnection: close\r\n\r\n%s", good);
   rm_answered("a-ended-by-close", reply, true, 0, close_each);
   xstring packed;
   gzip_stored(good, packed);
   make_reply(reply, "207 Multi-Status", packed, packed.length(), 0, "Content-Encoding: gzip\r\n");
   rm_answered("a-gzip", reply, false, 0, close_each);

   // without PROPFIND: 501 as well as 405
   make_reply(reply, "501 Not Implemented", "no", 2);
   rm_answered("a-501", reply, false, 0, close_each);
   make_reply(reply, "405 Method Not Allowed", "no", 2);
   rm_answered("a-405", reply, false, 0, close_each);
}

// A server without PROPFIND: only a HEAD which succeeds lets the DELETE go.
static void head_answered(const char *name, const char *answer, bool then_close, const char *why, bool close_each)
{
   new_case(looped(name, 0, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/f", "data");
   srv.close_each = close_each;
   xstring reply;
   reply.set(answer);
   srv.SetHeadReply("/pub/f", reply, then_close);
   const bool ok = in_pub(srv, "rm f");
   const int before = failures;
   if(why) {
      CHECK(!ok && said(why));
      CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/f"));
   } else {
      CHECK(ok && !srv.tree.Has("/pub/f"));
   }
   CHECK(srv.Count("HEAD /pub/f ") >= 1);
   if(failures != before)
      show_failure(srv);
}

static void test_rm_head_answers(bool close_each)
{
   head_answered("h-204", "HTTP/1.1 204 No Content\r\n\r\n", false, 0, close_each);
   head_answered("h-length", "HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\n", false, 0, close_each);
   head_answered("h-403", EMPTY_REPLY("403 Forbidden", ""), false, NOT_TOLD ": 403", close_each);
   head_answered("h-405", EMPTY_REPLY("405 Method Not Allowed", ""), false, NOT_TOLD, close_each);
   head_answered("h-500", EMPTY_REPLY("500 Internal Server Error", ""), false, NOT_TOLD, close_each);
   head_answered("h-404", EMPTY_REPLY("404 Not Found", ""), false, "404 Not Found (f)", close_each);
   head_answered("h-elsewhere", EMPTY_REPLY("301 Moved Permanently", "Location: /pub/g\r\n"), false, NOT_TOLD,
                 close_each);
   head_answered("h-nowhere", EMPTY_REPLY("302 Found", ""), false, NOT_TOLD, close_each);
   head_answered("h-dir", EMPTY_REPLY("301 Moved Permanently", "Location: /pub/f/\r\n"), false, IS_DIR("f"),
                 close_each);
   head_answered("h-dir-relative", EMPTY_REPLY("302 Found", "Location: f/\r\n"), false, IS_DIR("f"), close_each);
   head_answered("h-dir-url", EMPTY_REPLY("308 Permanent Redirect", "Location: https://other.example/pub/f/?x=1\r\n"),
                 false, IS_DIR("f"), close_each);
   head_answered("h-garbage", "<html>200 OK</html>\r\n\r\n", true, NOT_TOLD, close_each);
   head_answered("h-cut", "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n", true, "max-retries exceeded", close_each);
   head_answered("h-503", EMPTY_REPLY("503 Service Unavailable", ""), false, "max-retries exceeded", close_each);
}

static int connection_of(const MockHttpServer &srv, const char *request);

// The body of a HEAD reply can come late, and then stands where the reply to the
// DELETE is expected: it is not taken for a success.
static void test_rm_late_head_body(const char *name, const char *body)
{
   new_case(name);
   MockHttpServer srv;
   srv.tree.AddFile("/pub/f", "data");
   xstring reply;
   reply.set("HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n");
   srv.SetHeadReply("/pub/f", reply);
   srv.SetLateHeadBody(body);
   srv.SetDeleteReply(EMPTY_REPLY("403 Forbidden", ""));
   const int before = failures;
   CHECK(!in_pub(srv, "rm f"));
   CHECK(said("no status line"));
   CHECK(srv.tree.Has("/pub/f") && sent(srv, "DELETE", "f") == 1);
   if(failures != before)
      show_failure(srv);
}

// A reply to a DELETE without a status line says nothing.
static void test_delete_no_status_line(const char *name, const char *command)
{
   new_case(name);
   MockHttpServer srv;
   srv.tree.AddFile("/pub/f", "data");
   srv.tree.AddDir("/pub/empty");
   srv.EnablePropfind();
   srv.SetDeleteReply("<html>refused</html>\r\n\r\n");
   const int before = failures;
   CHECK(!in_pub(srv, command));
   CHECK(said("no status line"));
   CHECK(srv.Count("DELETE ") == 1);
   if(failures != before)
      show_failure(srv);
}

// The server asks for a login on the HEAD only.
static void test_rm_head_auth(int close_each)
{
   new_case(looped("head-401", 0, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.tree.AddFile("/pub/b", "data");
   srv.close_each = close_each;
   srv.RequireAuthForHead("/pub/a", "u", "right");
   const int before = failures;
   CHECK(in_pub(srv, "rm a", "u:right@", "set net:max-retries 3; ") && !srv.tree.Has("/pub/a"));
   CHECK(sent(srv, "PROPFIND", "a") == 2 && sent(srv, "HEAD", "a") == 2 && sent(srv, "DELETE", "a") == 1);
   srv.RequireAuthForHead("/pub/b", "u", "right");
   CHECK(!in_pub(srv, "rm b", "u:wrong@", "set net:max-retries 5; "));
   CHECK(said("401") && srv.tree.Has("/pub/b") && sent(srv, "DELETE", "b") == 0);
   if(failures != before)
      show_failure(srv);
}

// The 405 is complete and the connection is lost after it.
static void test_rm_405_lost(int close_each)
{
   new_case(looped("405-lost", 0, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.close_each = close_each;
   xstring reply;
   make_reply(reply, "405 Method Not Allowed", "no", 2);
   srv.SetPropfind0Reply(reply, true);
   const int before = failures;
   CHECK(in_pub(srv, "rm a", "", "set net:max-retries 3; ") && !srv.tree.Has("/pub/a"));
   CHECK(sent(srv, "HEAD", "a") >= 1 && sent(srv, "DELETE", "a") == 1);
   const char *log = srv.log.get();
   CHECK(strstr(log, "HEAD /pub/a ") < strstr(log, "DELETE /pub/a "));
   if(failures != before)
      show_failure(srv);
}

// hftp:use-head no (there is no such setting for http) makes a GET of the HEAD:
// its body, which here never comes, is not read, and the connection is closed.
static void test_rm_no_head(int close_each)
{
   new_case(looped("no-head", 0, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.close_each = close_each;
   xstring reply;
   reply.set("HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\n");
   srv.SetHeadReply("/pub/a", reply);
   srv.AnswerGetAsHead();
   const int before = failures;
   xstring cmd;
   cmd.setf(RM_SETUP "set hftp:use-head no; set hftp:proxy http://127.0.0.1:%d; open hftp://ftp.invalid/; rm pub/a",
            srv.Port());
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(lftp.Succeeded() && !srv.tree.Has("/pub/a"));
   const int got = connection_of(srv, "GET ftp://ftp.invalid/pub/a ");
   CHECK(got != 0 && got != connection_of(srv, "DELETE ftp://ftp.invalid/pub/a "));
   CHECK(!srv.Saw("HEAD ftp://ftp.invalid/pub/a "));
   if(failures != before)
      show_failure(srv);
}

// Names which are written otherwise in a request and in an answer.
static void test_rm_names(int dav, int close_each)
{
   new_case(looped("rm-names", dav, close_each));
   MockHttpServer srv;
   static const char *const names[] = { "sp ace", "per%cent", "q?#&=+", "\xc3\xa9", "sub/~x", "~bob", "x.tgz" };
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
      srv.tree.AddFile(xstring::format("/pub/%s", names[i]), "data");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = close_each;
   const bool ok = in_pub(srv, "rm 'sp ace' per%cent 'q?#&=+' \xc3\xa9 sub/~x ./~bob x.tgz");
   CHECK(ok);
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
      CHECK(!srv.tree.Has(xstring::format("/pub/%s", names[i])));
   if(!ok)
      show_failure(srv);
}

// The connection (cN) of the request which starts like this, 0 if none does.
static int connection_of(const MockHttpServer &srv, const char *request)
{
   const char *log = srv.log.get();
   const char *at = log ? strstr(log, request) : 0;
   if(!at)
      return 0;
   while(at > log && !(at[0] == 'c' && isdigit(static_cast<unsigned char>(at[1])) && at[-1] == '\n'))
      at--;
   return atoi(at + 1);
}

// FTP through an HTTP proxy. use_head no: the HEAD is a GET, of which nothing is
// read.
static void test_rm_hftp(const char *name, bool use_head)
{
   new_case(name);
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.tree.AddFile("/pub/full/f", "kept");
   const char *const head = use_head ? "HEAD" : "GET";
   xstring cmd;
   cmd.setf(RM_SETUP "set hftp:use-head %s; set hftp:proxy http://127.0.0.1:%d; open hftp://ftp.invalid/; rm pub/a",
            use_head ? "yes" : "no", srv.Port());
   const int before = failures;
   {
      Lftp lftp("-c", cmd, SEPARATE);
      CHECK(finish(srv, lftp));
      CHECK(lftp.Succeeded() && !srv.tree.Has("/pub/a"));
   }
   CHECK(srv.Saw("PROPFIND ftp://ftp.invalid/pub/a HTTP/1.1"));
   CHECK(srv.Saw(xstring::format("%s ftp://ftp.invalid/pub/a HTTP/1.1", head)));
   CHECK(srv.Saw("DELETE ftp://ftp.invalid/pub/a HTTP/1.1"));
   if(!use_head) {
      const int got = connection_of(srv, "GET ftp://ftp.invalid/pub/a ");
      CHECK(got != 0 && got != connection_of(srv, "DELETE ftp://ftp.invalid/pub/a "));
   }
   cmd.setf(RM_SETUP "set hftp:use-head %s; set hftp:proxy http://127.0.0.1:%d; open hftp://ftp.invalid/; rm pub/full",
            use_head ? "yes" : "no", srv.Port());
   Lftp lftp("-c", cmd, SEPARATE);
   CHECK(finish(srv, lftp));
   CHECK(!lftp.Succeeded() && said("is a directory") && srv.tree.Has("/pub/full/f"));
   if(failures != before)
      show_failure(srv);
}

// A lost DELETE: the question comes again, and the tries have an end.
static void test_rm_lost_delete(int dav, int close_each)
{
   new_case(looped("rm-lost", dav, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = close_each;
   srv.LoseDeletes(1);
   const int before = failures;
   CHECK(in_pub(srv, "rm a", "", "set net:max-retries 3; ") && !srv.tree.Has("/pub/a"));
   CHECK(sent(srv, "PROPFIND", "a") == 2 && sent(srv, "DELETE", "a") == 2);
   CHECK(sent(srv, "HEAD", "a") == (dav ? 0 : 2));

   srv.tree.AddFile("/pub/b", "data");
   srv.LoseDeletes(1000);
   CHECK(!in_pub(srv, "rm b", "", "set net:max-retries 3; ") && said("max-retries exceeded"));
   CHECK(sent(srv, "DELETE", "b") >= 2 && sent(srv, "DELETE", "b") <= 4);
   if(failures != before)
      show_failure(srv);
}

// The server asks for a login on the DELETE: the questions come again.
static void test_rm_delete_auth(int dav, int close_each)
{
   new_case(looped("rm-auth", dav, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = close_each;
   srv.RequireAuthForDelete("u", "right");
   const int before = failures;
   CHECK(in_pub(srv, "rm a", "u:right@", "set net:max-retries 3; ") && !srv.tree.Has("/pub/a"));
   CHECK(sent(srv, "PROPFIND", "a") == 2);
   srv.tree.AddFile("/pub/b", "data");
   CHECK(!in_pub(srv, "rm b", "u:wrong@", "set net:max-retries 5; "));
   CHECK(said("401") && srv.tree.Has("/pub/b"));
   if(failures != before)
      show_failure(srv);
}

// A server which closes after every answer: the next request goes out at once,
// and neither the wait before a new connection nor the count of tries holds it.
static void test_rm_close_each(int dav)
{
   new_case(looped("rm-at-once", dav, 1));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "data");
   srv.tree.AddFile("/pub/b", "data");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = true;
   CHECK(in_pub(srv, "rm a b", "", "set net:reconnect-interval-base 1000; "));
   CHECK(!srv.tree.Has("/pub/a") && !srv.tree.Has("/pub/b"));
}

// mmv -e removes the target first. A target which is not there, or about which
// the server does not tell, is no reason to leave the source where it is.
static void test_mmv_remove_target(int dav, int close_each)
{
   new_case(looped("mmv-e", dav, close_each));
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a", "new a");
   srv.tree.AddFile("/pub/b", "new b");
   srv.tree.AddFile("/pub/to/b", "old b");
   if(dav)
      srv.EnablePropfind();
   srv.close_each = close_each;
   const int before = failures;
   CHECK(in_pub(srv, "mmv -e a b to/"));
   CHECK(srv.tree.Has("/pub/to/a") && srv.tree.Has("/pub/to/b") && !srv.tree.Has("/pub/a") && !srv.tree.Has("/pub/b"));
   CHECK(sent(srv, "DELETE", "to/a") == 0 && sent(srv, "DELETE", "to/b") == 1);
   if(failures != before)
      show_failure(srv);
}

// What rm -r costs for a hundred files.
static void test_rm_r_requests(int dav)
{
   new_case(looped("rm-r-100", dav, 0));
   MockHttpServer srv;
   for(int i = 0; i < 100; i++)
      srv.tree.AddFile(xstring::format("/pub/t/f%03d", i), "x");
   if(dav)
      srv.EnablePropfind();
   const bool ok = in_pub(srv, "rm -r t");
   const int propfind = srv.Count("PROPFIND /pub/"), head = srv.Count("HEAD /pub/t/f"),
             remove = srv.Count("DELETE /pub/"), get = srv.Count("GET /pub/");
   fprintf(stderr, "rm -r of 100 files, %s: GET %d, PROPFIND %d, HEAD %d, DELETE %d, %d connections\n",
           dav ? "WebDAV" : "no PROPFIND", get, propfind, head, remove, srv.accepted);
   // one question for the directory, too, which only a WebDAV server lets go
   CHECK(ok == (dav != 0));
   CHECK(propfind == 101 && head == (dav ? 0 : 100) && remove == (dav ? 101 : 100));
   CHECK(srv.accepted <= 5);   // as many as without the questions
}

static void test_rm()
{
   for(int dav = 0; dav < 2; dav++) {
      for(int close_each = 0; close_each < 2; close_each++) {
         test_rm_plain(dav, close_each);
         test_rm_r_index_lies(dav, close_each);
         test_move_index_lies("--Move", dav, close_each);
         test_move_index_lies("--Remove-source-files", dav, close_each);
         test_get_E(dav, close_each);
         test_get_E_lost_reply(dav, close_each);
         test_get_E_query(dav, close_each);
         test_get_E_delete_404(dav, close_each);
         test_rm_names(dav, close_each);
         test_rm_lost_delete(dav, close_each);
         test_rm_delete_auth(dav, close_each);
         test_mmv_remove_target(dav, close_each);
      }
      test_rm_close_each(dav);
      test_rm_r_requests(dav);
   }
   for(int close_each = 0; close_each < 2; close_each++) {
      test_mirror_e_index_lies(close_each);
      test_rm_refused_answers(close_each);
      test_rm_accepted_answers(close_each);
      test_rm_head_answers(close_each);
      test_move_lost_reply(close_each);
      test_get_E_only_if_cached(close_each);
      test_get_E_propfind_404(close_each);
      test_get_E_delete_refused("get-E-429-gone", EMPTY_REPLY("429 Too Many Requests", ""), "", close_each);
      test_get_E_delete_refused("get-E-401-gone",
         EMPTY_REPLY("401 Unauthorized", "WWW-Authenticate: Basic realm=\"mock\"\r\n"), "u:pw@", close_each);
      test_get_E_gateway("get-E-502", EMPTY_REPLY("502 Bad Gateway", ""), close_each);
      test_get_E_gateway("get-E-gw-504", EMPTY_REPLY("504 Gateway Timeout", ""), close_each);
      test_get_E_hftp(close_each);
      test_rm_head_auth(close_each);
      test_rm_405_lost(close_each);
      test_rm_no_head(close_each);
   }
   test_rm_late_head_body("late-head-body", "no\r\n");
   test_rm_late_head_body("late-head-blank", "\r\n");
   test_delete_no_status_line("delete-no-status", "rm f");
   test_delete_no_status_line("rmdir-no-status", "rmdir empty");
   test_local_source("put-E-local", false, false);
   test_local_source("put-E-local-gone", false, true);
   test_local_source("mirror-R-local", true, false);
   test_local_source("mirror-R-local-gone", true, true);
   test_rm_hftp("rm-hftp", true);
   test_rm_hftp("rm-hftp-get", false);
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

int main(int, char **argv)
{
   private_home(argv);
   if(!realpath("../src/lftp", lftp_path)) {
      fprintf(stderr, "no lftp binary: ../src/lftp\n");
      return 1;
   }
   absolute_module_path();
   signal(SIGPIPE, SIG_IGN);

   char dir[] = "/tmp/lftp-mirror-http.XXXXXX";
   if(!mkdtemp(dir)) {
      perror("mkdtemp");
      return 1;
   }
   top_dir.set(dir);
   setenv("HOME", dir, 1);
   setenv("LC_ALL", "C", 1);
   setenv("TERM", "xterm", 1);
   const char *const unset[] = { "LFTP_HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME",
                                 "http_proxy", "no_proxy" };
   for(size_t i = 0; i < sizeof(unset) / sizeof(unset[0]); i++)
      unsetenv(unset[i]);

   test_redirect_scan_all_first();
   test_redirect_source_failed();
   test_buffered_script();
   test_status_line();
   test_jobs_upload("jobs-mkdir", "MKCOL /dav/a", "\tmkdir `/dav/a?[7m' [");
   test_jobs_upload("jobs-cd", "HEAD /dav/a", "\tcd `/dav/a?[7m' [");
   test_jobs_list();

   test_move_all();
   test_move_excluded();
   test_move_failed_transfer();
   test_move_hidden();
   test_rmdir();
   test_rmdir_names();
   test_rmdir_settings();
   test_rm_r();
   test_rm_r_hidden();
   test_mirror_reverse();
   test_rmdir_says_which();
   test_refused_answers();
   test_question_unavailable();
   test_accepted_answers();
   test_no_propfind();
   test_proxy();
   test_hftp();
   test_lost_delete();
   test_lost_delete_always("lost-always", false);
   test_lost_delete_always("lost-always-close", true);
   test_delete_auth("delete-auth", false, false);
   test_delete_auth("delete-auth-new", true, false);
   test_delete_auth("delete-auth-close", false, true);
   test_delete_auth_wrong();
   test_auth();
   test_close_each();
   test_one_connection("one-connection", "rmdir empty & rmdir empty2 & wait all", 2);
   test_one_connection("one-connection-mirror", "mirror --Move --parallel=2 src tree", 5);
   test_rm();

   const pid_t rm = fork();
   if(rm == 0) {
      execlp("rm", "rm", "-rf", dir, static_cast<char *>(0));
      _exit(127);
   }
   if(rm > 0)
      waitpid(rm, 0, 0);
   return failures ? 1 : 0;
}
