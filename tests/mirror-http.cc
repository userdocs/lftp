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
// mirror in one state. lftp runs as a child and the server is stepped here
// meanwhile. lftp-mirror-script covers what needs no server.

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

   const pid_t rm = fork();
   if(rm == 0) {
      execlp("rm", "rm", "-rf", dir, static_cast<char *>(0));
      _exit(127);
   }
   if(rm > 0)
      waitpid(rm, 0, 0);
   return failures ? 1 : 0;
}
