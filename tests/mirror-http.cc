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
#include <limits.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <termios.h>
#include "api-mock-fs.h"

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
   test_one_connection("one-connection-mirror", "mirror --Move --parallel=2 src tree", 3);

   const pid_t rm = fork();
   if(rm == 0) {
      execlp("rm", "rm", "-rf", dir, static_cast<char *>(0));
      _exit(127);
   }
   if(rm > 0)
      waitpid(rm, 0, 0);
   return failures ? 1 : 0;
}
