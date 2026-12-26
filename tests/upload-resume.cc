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

// Uploads which go on at a position ("put -c", "reput", "mirror -R -c", a
// retry after a lost connection): when the server does not take the position,
// the file on it stays as it is and lftp says so. It never writes it again from
// its start by itself, and never reports success for a file which was emptied,
// cut or mixed. An upload which began at 0 and is tried again continues only
// where the server holds what this upload has sent. FTP (with FXP), HTTP and FISH; the lftp binary runs against the
// mock servers, and against a shell as the FISH server. The server's file is
// compared byte for byte.

#include <config.h>
#include <limits.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/wait.h>
#include "api-mock-ftp.h"
#include "FileAccess.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "log.h"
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

static void write_file(const char *name, const xstring &content, int mode = 0644)
{
   int fd = open(in_work(name), O_WRONLY | O_CREAT | O_TRUNC, mode);
   CHECK(fd >= 0);
   if(fd < 0)
      return;
   CHECK(write(fd, content.get(), content.length()) == static_cast<ssize_t>(content.length()));
   close(fd);
}

static void read_file(const char *name, xstring &out)
{
   out.set("");
   FILE *f = fopen(in_work(name), "r");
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
   case_name.set(name);
   work_dir.setf("%s/%d", top_dir.get(), ++case_number);
   CHECK(mkdir(work_dir, 0755) == 0);
}

// What the local file holds, and what the server's file held before: no byte of
// the one is at the same place in the other.
static void local_data(xstring &out, size_t n)
{
   mock_pattern(out, n);
}

static void old_data(xstring &out, size_t n)
{
   mock_pattern(out, n);
   char *b = out.get_non_const();
   for(size_t i = 0; i < n; i++)
      b[i] = static_cast<char>(b[i] ^ 0x55);
}

// What a resume which the server takes leaves: its own file, and the rest of
// the local one.
static void resumed_data(xstring &out, size_t old, size_t size)
{
   xstring local;
   local_data(local, size);
   old_data(out, old);
   out.append(local.get() + old, size - old);
}

static size_t difference(const char *a, size_t an, const xstring &want)
{
   const size_t n = an < want.length() ? an : want.length();
   for(size_t i = 0; i < n; i++) {
      if(a[i] != want.get()[i])
         return i;
   }
   return n;
}

static void check_bytes(const char *what, const char *got, size_t size, const xstring &want, int line)
{
   if(size == want.length() && !memcmp(got, want.get(), size))
      return;
   fprintf(stderr, "FAIL %s: line %d: %s has %zu bytes, not the expected %zu; the first difference at %zu\n",
           case_name.get(), line, what, size, want.length(), difference(got, size, want));
   failures++;
}

static void check_remote_at(const MockTree &tree, const char *path, const xstring &want, int line)
{
   const MockNode *n = tree.Find(path);
   if(!n) {
      fprintf(stderr, "FAIL %s: line %d: %s is gone\n", case_name.get(), line, path);
      failures++;
      return;
   }
   check_bytes(path, n->content.get(), n->content.length(), want, line);
}
#define CHECK_REMOTE(srv, path, want) check_remote_at((srv).tree, path, want, __LINE__)

static int count_of(const xstring &log, const char *what)
{
   int n = 0;
   for(const char *p = log.get(); p && (p = strstr(p, what)) != 0; p += strlen(what))
      n++;
   return n;
}

static const xstring *input;      // when set, lftp reads it from a pipe
static double time_limit = 40;   // seconds; a sanitizer build is slow

// Runs lftp with these commands and steps the servers meanwhile; its exit
// status, and its standard error in "err". 1000: it did not end.
static int run_lftp(const char *cmd_text, MockFtpServer *ftp = 0, MockFtpServer *ftp2 = 0,
                    MockHttpServer *http = 0)
{
   xstring cmd;
   cmd.vset("set net:max-retries 3; set net:timeout 30; set net:reconnect-interval-base 0; "
            "set net:reconnect-interval-multiplier 1; set cache:enable no; set xfer:log no; ", cmd_text, NULL);
   int in_pipe[2] = { -1, -1 };
   pid_t writer = -1;
   if(input) {
      CHECK(pipe(in_pipe) == 0);
      writer = fork();
      if(writer == 0) {
         close(in_pipe[0]);
         for(size_t done = 0; done < input->length();) {
            ssize_t n = write(in_pipe[1], input->get() + done, input->length() - done);
            if(n <= 0)
               break;
            done += n;
         }
         _exit(0);
      }
      close(in_pipe[1]);
   }
   const pid_t pid = fork();
   CHECK(pid >= 0);
   if(pid == 0) {
      if(chdir(work_dir) != 0)
         _exit(126);
      int in = input ? in_pipe[0] : open("/dev/null", O_RDONLY);
      dup2(in, 0);
      dup2(open("out", O_WRONLY | O_CREAT | O_TRUNC, 0644), 1);
      dup2(open("err", O_WRONLY | O_CREAT | O_TRUNC, 0644), 2);
      for(int fd = 3; fd < 1024; fd++)   // the sockets of the servers
         close(fd);
      execl(lftp_path, "lftp", "-c", cmd.get(), static_cast<const char *>(0));
      _exit(127);
   }
   if(input)
      close(in_pipe[0]);
   const double deadline = now() + time_limit;
   int status = -1;
   while(waitpid(pid, &status, WNOHANG) != pid) {
      if(now() >= deadline) {
         kill(pid, SIGKILL);
         waitpid(pid, &status, 0);
         CHECK(!"lftp did not end");
         if(writer > 0) {
            kill(writer, SIGKILL);
            waitpid(writer, 0, 0);
         }
         return 1000;
      }
      if(ftp)
         ftp->Step();
      if(ftp2)
         ftp2->Step();
      if(http)
         http->Step();
      usleep(200);
   }
   if(writer > 0)
      waitpid(writer, 0, 0);
   CHECK(WIFEXITED(status) && WEXITSTATUS(status) < 126);
   return WIFEXITED(status) ? WEXITSTATUS(status) : 1001;
}

static void check_status(bool success, int status, int line)
{
   if(success ? status == 0 : (status > 0 && status < 126))
      return;
   xstring err;
   read_file("err", err);
   fprintf(stderr, "FAIL %s: line %d: exit status %d\n%s", case_name.get(), line, status, err.get());
   failures++;
}
#define CHECK_OK(status) check_status(true, status, __LINE__)
#define CHECK_FAILS(status) check_status(false, status, __LINE__)

static void check_said(const char *what, int line)
{
   xstring err;
   read_file("err", err);
   if(strstr(err, what))
      return;
   fprintf(stderr, "FAIL %s: line %d: not said: %s\n%s", case_name.get(), line, what, err.get());
   failures++;
}
#define CHECK_SAID(what) check_said(what, __LINE__)

// --------------------------------------------------------------------------
// FTP

#define HOME_DIR "/srv/ftp"
#define F HOME_DIR "/f"

static const size_t OLD = 5000, SIZE = 20000;

struct FtpCase {
   MockFtpServer srv;
   xstring old;

   // The server has "f", the local directory has the longer "f".
   FtpCase(size_t old_size = OLD, size_t local_size = SIZE)
   {
      srv.allow_stor = true;
      old_data(old, old_size);
      srv.tree.AddFile(F)->content.nset(old.get(), static_cast<int>(old.length()));
      xstring local;
      local_data(local, local_size);
      write_file("f", local);
   }
   int Run(const char *cmds)
   {
      xstring cmd;
      cmd.setf("open ftp://127.0.0.1:%d; %s", srv.Port(), cmds);
      return run_lftp(cmd, &srv);
   }
};

// "REST" refused, as unusable (501) or unknown (502): nothing is stored.
static void test_refused(const char *name, const char *command, const char *reply)
{
   new_case(xstring::format("ftp REST %.3s: %s", reply, name));
   FtpCase ftp;
   ftp.srv.refuse_rest = true;
   ftp.srv.rest_refusal.set(reply);
   CHECK_FAILS(ftp.Run(command));
   CHECK_REMOTE(ftp.srv, F, ftp.old);
   CHECK(!ftp.srv.Saw("STOR"));
   CHECK_SAID("cannot resume the upload");
}

static void test_refused_mirror(const char *reply)
{
   new_case(xstring::format("ftp REST %.3s: mirror -R -c", reply));
   FtpCase ftp;
   CHECK(mkdir(in_work("src"), 0755) == 0);
   xstring local, small;
   local_data(local, SIZE);
   write_file("src/f", local);
   small.set("new");
   write_file("src/new", small);
   ftp.srv.tree.AddFile(HOME_DIR "/t/f")->content.nset(ftp.old.get(), static_cast<int>(ftp.old.length()));
   ftp.srv.refuse_rest = true;
   ftp.srv.rest_refusal.set(reply);
   CHECK_FAILS(ftp.Run("mirror -R -c --ignore-time src t"));
   CHECK_REMOTE(ftp.srv, HOME_DIR "/t/f", ftp.old);
   CHECK_REMOTE(ftp.srv, HOME_DIR "/t/new", small);   // the rest goes on
}

// After a server has said that it has no REST, the session asks no more.
static void test_unknown_twice()
{
   new_case("ftp REST 502: two files");
   FtpCase ftp;
   ftp.srv.tree.AddFile(HOME_DIR "/g")->content.nset(ftp.old.get(), static_cast<int>(ftp.old.length()));
   ftp.srv.refuse_rest = true;
   ftp.srv.rest_refusal.set("502 REST not implemented");
   CHECK_FAILS(ftp.Run("set cmd:fail-exit no; put -c f; put -c f -o g; exit 1"));
   CHECK_REMOTE(ftp.srv, F, ftp.old);
   CHECK_REMOTE(ftp.srv, HOME_DIR "/g", ftp.old);
   CHECK(count_of(ftp.srv.log, " REST ") == 1);
   CHECK(!ftp.srv.Saw("STOR"));
}

// REST is taken and the STOR after it is not.
static void test_stor_refused(const char *reply)
{
   new_case(xstring::format("ftp STOR refused after REST: %s", reply));
   FtpCase ftp;
   ftp.srv.stor_after_rest.set(reply);
   CHECK_FAILS(ftp.Run("put -c f"));
   CHECK_REMOTE(ftp.srv, F, ftp.old);
   CHECK(count_of(ftp.srv.log, " STOR ") == 1);
   CHECK_SAID(reply + 4);
}

static void test_no_rest_stor()
{
   new_case("ftp:rest-stor no");
   FtpCase ftp;
   CHECK_FAILS(ftp.Run("set ftp:rest-stor no; put -c f"));
   CHECK_REMOTE(ftp.srv, F, ftp.old);
   CHECK(!ftp.srv.Saw("STOR"));
   CHECK_SAID("ftp:rest-stor");
}

static void test_honoured(const char *name, const char *command, const char *set)
{
   new_case(xstring::format("ftp resumed: %s %s", name, set));
   FtpCase ftp;
   xstring cmds, want;
   cmds.vset(set, command, NULL);
   CHECK_OK(ftp.Run(cmds));
   resumed_data(want, OLD, SIZE);
   CHECK_REMOTE(ftp.srv, F, want);
   CHECK(ftp.srv.Saw("REST 5000") && ftp.srv.Saw("STOR f"));
}

// The server says that it takes the position and writes from the start: the
// file is damaged, lftp has to say so. The next upload of the session is not
// tried: its file stays.
static void test_ignored()
{
   new_case("ftp REST ignored");
   FtpCase ftp;
   ftp.srv.tree.AddFile(HOME_DIR "/g")->content.nset(ftp.old.get(), static_cast<int>(ftp.old.length()));
   ftp.srv.ignore_rest = true;
   CHECK_FAILS(ftp.Run("set cmd:fail-exit no; put -c f; put -c f -o g; exit 1"));
   CHECK_SAID("did not continue at the restart position");
   CHECK_REMOTE(ftp.srv, HOME_DIR "/g", ftp.old);
   CHECK(count_of(ftp.srv.log, " STOR ") == 1);
}

// The server loses every connection after `drop` bytes of the first upload; the
// core goes on by itself. With a small send buffer the connection is lost before
// the local file has been read to its end.
static const size_t BIG = 600000, DROP = 200000;
#define SMALL_BUFFER "set net:socket-buffer 16384; "

static void test_retry(const char *name, const char *command, bool refuse_after, bool refuse_stor,
                       bool ignore)
{
   new_case(xstring::format("ftp lost connection: %s", name));
   FtpCase ftp(OLD, BIG);
   const bool resume = strstr(command, "-c") != 0;
   if(!resume) {
      // an ordinary upload replaces what is there
      ftp.old.set("");
      ftp.srv.tree.Find(F)->content.set("");
   }
   ftp.srv.drop_store_after = DROP;
   ftp.srv.refuse_rest_after_drop = refuse_after;
   ftp.srv.ignore_rest = ignore;
   if(refuse_stor)
      ftp.srv.stor_after_rest.set("451 Append/Restart not permitted, try again");
   xstring cmds;
   cmds.vset(SMALL_BUFFER, command, NULL);
   const int status = ftp.Run(cmds);
   CHECK(ftp.srv.drop_store_after == -1);   // it happened

   xstring local, want;
   local_data(local, BIG);
   if(resume)
      resumed_data(want, OLD, BIG);
   else
      want.set(local);
   if(ignore) {
      CHECK_FAILS(status);
      CHECK_SAID("did not continue at the restart position");
   } else if(resume && refuse_after) {
      // what was there, and what had arrived
      CHECK_FAILS(status);
      const size_t n = resume ? OLD + DROP : DROP;
      xstring part;
      part.nset(want.get(), static_cast<int>(n));
      CHECK_REMOTE(ftp.srv, F, part);
      CHECK_SAID("cannot resume the upload");
   } else {
      CHECK_OK(status);
      CHECK_REMOTE(ftp.srv, F, want);
      if(!refuse_after && !refuse_stor)   // what had arrived is not sent again
         CHECK(ftp.srv.Saw(resume ? "REST 205000" : "REST 200000"));
   }
}

// The server shows the old file until an upload is complete, and the first one
// is lost: what it shows then is not a part of what was sent.
static const size_t HUGE_SIZE = 4000000;

static void test_hidden(size_t old_size)
{
   new_case(xstring::format("ftp lost connection, the old file of %zu bytes is still shown", old_size));
   FtpCase ftp(old_size, HUGE_SIZE);
   ftp.srv.hidden_store = true;
   ftp.srv.drop_store_after = DROP;
   CHECK_OK(ftp.Run(SMALL_BUFFER "put f"));
   CHECK(ftp.srv.drops == 1);
   xstring want;
   local_data(want, HUGE_SIZE);
   CHECK_REMOTE(ftp.srv, F, want);
}

// The old file is shorter than what lftp had taken for sending, but longer than
// what left it: with TLS that can be the whole buffer.
static void test_hidden_unsent()
{
   new_case("ftp lost connection, the old file is longer than what left lftp");
   FtpCase ftp(2000000, HUGE_SIZE);
   ftp.srv.hidden_store = true;
   ftp.srv.drop_store_after = DROP;
   ftp.srv.drop_wait_ms = 500;   // lftp fills its buffer meanwhile
   CHECK_OK(ftp.Run(SMALL_BUFFER "set xfer:buffer-size 8000000; put f"));
   CHECK(ftp.srv.drops == 1);
   xstring want;
   local_data(want, HUGE_SIZE);
   CHECK_REMOTE(ftp.srv, F, want);
}

// With the usual buffers lftp has nothing left to write when the connection is
// lost, and has read on in the local file: none of that may land where the next
// try starts.
static void test_retry_read_ahead(bool resume)
{
   new_case(xstring::format("ftp lost connection, the local file read ahead: %s", resume ? "put -c" : "put"));
   // (without -c the shown file is longer than anything sent: the next try
   // starts at 0)
   FtpCase ftp(resume ? OLD : 5000000, HUGE_SIZE);
   ftp.srv.drop_store_after = DROP;
   ftp.srv.hidden_store = !resume;
   CHECK_OK(ftp.Run(resume ? "put -c f" : "put f"));
   CHECK(ftp.srv.drops == 1);
   xstring want;
   if(resume)
      resumed_data(want, OLD, HUGE_SIZE);
   else
      local_data(want, HUGE_SIZE);
   CHECK_REMOTE(ftp.srv, F, want);
}

// The connection is lost at "STOR": nothing of the file has changed.
static void test_lost_at_stor()
{
   new_case("ftp connection lost at STOR");
   FtpCase ftp;
   ftp.srv.drop_at_stor = true;
   CHECK_OK(ftp.Run("put f"));
   CHECK(!ftp.srv.drop_at_stor);
   xstring want;
   local_data(want, SIZE);
   CHECK_REMOTE(ftp.srv, F, want);
}

// Data goes to a server which has not said that it takes "STOR" (lftp waits
// only so long for that), and the connection is lost.
static void test_lost_without_150()
{
   new_case("ftp connection lost, STOR never accepted");
   FtpCase ftp(OLD, BIG);
   ftp.srv.hidden_store = true;
   ftp.srv.no_150 = true;
   ftp.srv.drop_store_after = DROP;
   CHECK_OK(ftp.Run(SMALL_BUFFER "set ftp:waiting-150-timeout 1; put f"));
   CHECK(ftp.srv.drops == 1);
   xstring want;
   local_data(want, BIG);
   CHECK_REMOTE(ftp.srv, F, want);
}

// Every upload is lost, but each gets further than the one before: they are not
// counted against net:max-retries.
static void test_every_upload_lost_but_resumed()
{
   new_case("ftp every upload lost, each one further");
   FtpCase ftp(0, BIG);
   ftp.srv.drop_store_after = 250000;
   ftp.srv.drop_every_store = true;
   CHECK_OK(ftp.Run(SMALL_BUFFER "set net:max-retries 1; put f"));
   CHECK(ftp.srv.drops == 2);
   xstring want;
   local_data(want, BIG);
   CHECK_REMOTE(ftp.srv, F, want);
}

// Every upload is lost and can only be started again from 0: net:max-retries
// ends it.
static void test_every_upload_lost(bool no_size)
{
   new_case(xstring::format("ftp every upload lost, %s refused", no_size ? "SIZE" : "REST"));
   FtpCase ftp(0, BIG);
   ftp.srv.drop_store_after = DROP;
   ftp.srv.drop_every_store = true;
   ftp.srv.no_size_after_drop = no_size;
   ftp.srv.refuse_rest_after_drop = !no_size;
   CHECK_FAILS(ftp.Run(SMALL_BUFFER "put f"));
   CHECK_SAID("max-retries exceeded");
   // the first one, and net:max-retries 3 more (also where the session itself
   // starts over after "REST")
   CHECK(ftp.srv.drops == 4);
}

// The source ends before the position at which the target is continued.
static void test_pipe_short(size_t old_size)
{
   new_case(xstring::format("ftp put -c from a short pipe, %zu bytes there", old_size));
   FtpCase ftp(old_size, 0);
   xstring text;
   text.set("short");
   input = &text;
   time_limit = 15;
   const int status = ftp.Run("put -c /dev/stdin -o f");
   input = 0;
   time_limit = 40;
   CHECK_FAILS(status);
   CHECK_SAID("the source ends before");
   CHECK_REMOTE(ftp.srv, F, ftp.old);
}

// The part of the pipe before the position is read and dropped, and no more.
static void test_pipe_long(size_t old_size, size_t n)
{
   new_case(xstring::format("ftp put -c from a pipe of %zu bytes, %zu there", n, old_size));
   FtpCase ftp(old_size, 0);
   xstring local, want;
   local_data(local, n);
   input = &local;
   const int status = ftp.Run("put -c /dev/stdin -o f");
   input = 0;
   CHECK_OK(status);
   resumed_data(want, old_size, n);
   CHECK_REMOTE(ftp.srv, F, want);
}

// "get -c" from HTTP, which does not tell the length, onto a longer file of an
// FTP server.
static void test_no_length_source(size_t old_size)
{
   new_case(xstring::format("get -c from HTTP without a length, %zu bytes there", old_size));
   FtpCase ftp(old_size, 0);
   MockHttpServer http;
   http.no_length = true;
   xstring src;
   local_data(src, 100);
   http.tree.AddFile("/src")->content.nset(src.get(), static_cast<int>(src.length()));
   xstring cmd;
   cmd.setf("get -c http://127.0.0.1:%d/src -o ftp://127.0.0.1:%d/f", http.Port(), ftp.srv.Port());
   time_limit = 15;
   const int status = run_lftp(cmd, &ftp.srv, 0, &http);
   time_limit = 40;
   CHECK_FAILS(status);
   CHECK_SAID("the source ends before");
   CHECK_REMOTE(ftp.srv, F, ftp.old);
}

// The connection is lost when the local file has been read to its end: the end
// must not be sent again before the data is.
static void test_retry_after_end()
{
   new_case("ftp lost connection after the end of the local file");
   FtpCase ftp(0, BIG);
   ftp.srv.drop_store_after = DROP;
   CHECK_OK(ftp.Run("put f"));
   CHECK(ftp.srv.drop_store_after == -1);
   xstring want;
   local_data(want, BIG);
   CHECK_REMOTE(ftp.srv, F, want);
}

// A resumed upload which cannot learn the size again is not written from the
// start.
static void test_retry_size_unknown()
{
   new_case("ftp lost connection: put -c, SIZE refused then");
   FtpCase ftp(OLD, BIG);
   ftp.srv.drop_store_after = DROP;
   ftp.srv.no_size_after_drop = true;
   CHECK_FAILS(ftp.Run(SMALL_BUFFER "put -c f"));
   CHECK(ftp.srv.drop_store_after == -1);
   xstring all, part;
   resumed_data(all, OLD, BIG);
   part.nset(all.get(), static_cast<int>(OLD + DROP));
   CHECK_REMOTE(ftp.srv, F, part);
   CHECK_SAID("cannot resume the upload");
}

// An operation which is given up between "REST" and its answer: the position
// must not be left for the next upload of the connection.
static void step(MockFtpServer &srv)
{
   srv.Step();
   SMTask::Schedule();
   usleep(200);
}

static int upload(FileAccess *fa, MockFtpServer &srv, const char *text)
{
   const double deadline = now() + 20;
   bool written = false;
   while(now() < deadline) {
      step(srv);
      int res;
      if(!written) {
         res = fa->Write(text, static_cast<int>(strlen(text)));
         if(res >= 0) {
            written = res > 0;
            continue;
         }
      } else
         res = fa->StoreStatus();
      if(res != FA::DO_AGAIN && res != FA::IN_PROGRESS)
         return res;
   }
   return FA::IN_PROGRESS;
}

static void test_given_up()
{
   new_case("ftp given up between REST and STOR");
   FtpCase ftp;
   ftp.srv.hold_verb.set("REST");
   ftp.srv.hold_in_order = true;
   xstring port;
   port.setf("%d", ftp.srv.Port());
   SMTaskRef<FileAccess> fa(FileAccess::New("ftp", "127.0.0.1", port));
   fa->SetSize(SIZE);
   fa->Open("f", FA::STORE, OLD);
   double deadline = now() + 20;
   while(!ftp.srv.Saw("REST 5000") && now() < deadline)
      step(ftp.srv);
   CHECK(ftp.srv.Saw("REST 5000"));
   fa.get_non_const()->Close();
   ftp.srv.Release();
   deadline = now() + 1;
   while(now() < deadline)
      step(ftp.srv);
   CHECK_REMOTE(ftp.srv, F, ftp.old);

   fa->SetSize(3);
   fa->Open("g", FA::STORE);
   CHECK(upload(fa.get_non_const(), ftp.srv, "abc") == FA::OK);
   xstring abc;
   abc.set("abc");
   CHECK_REMOTE(ftp.srv, HOME_DIR "/g", abc);
   CHECK(ftp.srv.accepted == 1);   // the same connection
}

// --------------------------------------------------------------------------
// FTP to FTP: "src" of one server to "dst" of the other, which has a part.

struct PairCase {
   MockFtpServer from, to;
   xstring old;
   size_t size;

   PairCase(size_t old_size, size_t n) : size(n)
   {
      to.allow_stor = true;
      old_data(old, old_size);
      to.tree.AddFile(HOME_DIR "/dst")->content.nset(old.get(), static_cast<int>(old.length()));
      xstring local;
      local_data(local, n);
      from.tree.AddFile(HOME_DIR "/src")->content.nset(local.get(), static_cast<int>(local.length()));
   }
   int Run(const char *set, const char *command)
   {
      xstring cmd;
      cmd.setf("%s%s ftp://127.0.0.1:%d/src -o ftp://127.0.0.1:%d/dst", set, command, from.Port(), to.Port());
      return run_lftp(cmd, &from, &to);
   }
   bool Fxp() const { return from.Saw("PORT ") || to.Saw("PORT "); }
};

static const size_t LONG_OLD = 10000, LONG_SIZE = 40000;

static void test_fxp_resumed(const char *set)
{
   new_case(xstring::format("ftp to ftp resumed %s", set));
   PairCase p(LONG_OLD, LONG_SIZE);
   CHECK_OK(p.Run(set, "get -c"));
   xstring want;
   resumed_data(want, LONG_OLD, LONG_SIZE);
   CHECK_REMOTE(p.to, HOME_DIR "/dst", want);
   CHECK(p.Fxp() == !strstr(set, "use-fxp no"));
}

// The target does not take the position.
static void test_fxp_target(const char *what)
{
   new_case(xstring::format("fxp target: %s", what));
   PairCase p(LONG_OLD, LONG_SIZE);
   if(!strcmp(what, "refuses REST"))
      p.to.refuse_rest = true;
   else if(!strcmp(what, "refuses STOR"))
      p.to.stor_after_rest.set("550 REST not allowed here");
   else
      p.to.ignore_rest = true;
   CHECK_FAILS(p.Run("", "get -c"));
   // a refused "REST" comes before there is a data connection to tell the source
   if(p.to.refuse_rest)
      CHECK(!p.to.Saw("STOR") && !p.from.Saw("RETR"));
   else
      CHECK(p.Fxp());
   if(!p.to.ignore_rest)
      CHECK_REMOTE(p.to, HOME_DIR "/dst", p.old);
}

// The source does not take it: its data is read and dropped up to there.
static void test_fxp_source(const char *set)
{
   new_case(xstring::format("ftp to ftp, source refuses REST %s", set));
   PairCase p(LONG_OLD, LONG_SIZE);
   p.from.refuse_rest = true;
   CHECK_OK(p.Run(set, "get -c"));
   xstring want;
   resumed_data(want, LONG_OLD, LONG_SIZE);
   CHECK_REMOTE(p.to, HOME_DIR "/dst", want);
}

// An ordinary copy, lost in the middle, to a target with ftp:rest-stor off.
static void test_fxp_retry_no_rest_stor()
{
   new_case("fxp lost connection, ftp:rest-stor no");
   PairCase p(0, BIG);
   p.to.drop_store_after = DROP;
   CHECK_OK(p.Run("set ftp:rest-stor no; " SMALL_BUFFER, "get"));
   CHECK(p.to.drop_store_after == -1);
   CHECK(p.Fxp());
   xstring want;
   local_data(want, BIG);
   CHECK_REMOTE(p.to, HOME_DIR "/dst", want);
}

// An ordinary copy whose first try ends before anything is stored: what the
// target holds is the old file, and none of it is taken for the new one.
static void test_copy_before_stor(const char *what, size_t old_size)
{
   new_case(xstring::format("ftp to ftp, %s, %zu bytes there", what, old_size));
   PairCase p(old_size, LONG_SIZE);
   if(!strcmp(what, "source refuses PORT"))
      p.from.refuse_port = true;
   else if(!strcmp(what, "target refuses PASV"))
      p.to.refuse_pasv = true;
   else
      p.from.refuse_port = p.to.refuse_port = true;   // a plain copy in the end
   CHECK_OK(p.Run("", "get"));
   xstring want;
   local_data(want, LONG_SIZE);
   CHECK_REMOTE(p.to, HOME_DIR "/dst", want);
}

// An ordinary copy, lost in the middle. With "hidden" the old file is still
// shown then.
static void test_copy_lost(bool hidden, size_t old_size)
{
   new_case(xstring::format("fxp lost connection, %s, %zu bytes there", hidden ? "old file shown" : "a part there",
                            old_size));
   PairCase p(old_size, BIG);
   p.to.hidden_store = hidden;
   p.to.drop_store_after = DROP;
   CHECK_OK(p.Run(SMALL_BUFFER, "get"));
   CHECK(p.to.drops == 1);
   CHECK(p.Fxp());
   xstring want;
   local_data(want, BIG);
   CHECK_REMOTE(p.to, HOME_DIR "/dst", want);
}

// --------------------------------------------------------------------------
// HTTP and hftp: a PUT cannot ask the server to continue a file.

struct HttpCase {
   MockHttpServer srv;
   xstring old;

   // hftp names a file of the FTP server with its type after it.
   HttpCase(size_t old_size = OLD, size_t local_size = SIZE, const char *path = "/f")
   {
      srv.allow_put = true;
      old_data(old, old_size);
      srv.tree.AddFile(path)->content.nset(old.get(), static_cast<int>(old.length()));
      xstring local;
      local_data(local, local_size);
      write_file("f", local);
   }
   int Run(const char *cmds, bool hftp = false)
   {
      xstring cmd;
      if(hftp)
         cmd.setf("set ftp:proxy http://127.0.0.1:%d; open ftp://127.0.0.1:2121; %s", srv.Port(), cmds);
      else
         cmd.setf("open http://127.0.0.1:%d; %s", srv.Port(), cmds);
      return run_lftp(cmd, 0, 0, &srv);
   }
};

static void test_http_resume(const char *command, bool hftp)
{
   new_case(xstring::format("%s %s", hftp ? "hftp" : "http", command));
   const char *path = hftp ? "/f;type=i" : "/f";
   HttpCase http(OLD, SIZE, path);
   CHECK_FAILS(http.Run(command, hftp));
   CHECK_REMOTE(http.srv, path, http.old);
   CHECK(!http.srv.Saw("PUT "));
   CHECK_SAID("cannot resume the upload");
}

static void test_http_complete()
{
   new_case("http put -c, the file is complete");
   HttpCase http(SIZE, SIZE);
   CHECK_OK(http.Run("put -c f"));
   CHECK_REMOTE(http.srv, "/f", http.old);
   CHECK(!http.srv.Saw("PUT "));
}

static void test_http_retry()
{
   new_case("http lost connection");
   HttpCase http(0, BIG);
   http.srv.drop_put_after = DROP;
   CHECK_OK(http.Run(SMALL_BUFFER "put f"));
   CHECK(http.srv.drop_put_after == -1);
   xstring want;
   local_data(want, BIG);
   CHECK_REMOTE(http.srv, "/f", want);
}

static void test_http_every_put_lost()
{
   new_case("http every upload lost");
   HttpCase http(0, BIG);
   http.srv.drop_put_after = DROP;
   http.srv.drop_every_put = true;
   CHECK_FAILS(http.Run(SMALL_BUFFER "put f"));
   CHECK_SAID("max-retries exceeded");
   CHECK(http.srv.Count("PUT ") == 4);
}

// --------------------------------------------------------------------------
// FISH: the server is a shell in the directory "root".

static void make_fish_server(const char *run)
{
   CHECK(mkdir(in_work("root"), 0755) == 0);
   CHECK(mkdir(in_work("bin"), 0755) == 0);
   xstring script;
   script.setf("#!/bin/sh\necho FISH:\ncd \"%s/root\" || exit 1\nPATH=\"%s/bin:$PATH\"\n%s\n",
               work_dir.get(), work_dir.get(), run);
   write_file("server", script, 0700);
}

// A program which the server finds before the real one.
static void make_tool(const char *name, const char *text)
{
   xstring script;
   script.setf("#!/bin/sh\n%s\n", text);
   write_file(xstring::format("bin/%s", name), script, 0700);
}

static int run_fish(const char *cmds)
{
   xstring cmd;
   cmd.setf("set fish:connect-program %s/server; open fish://u:x@localhost; %s", work_dir.get(), cmds);
   return run_lftp(cmd);
}

static void check_root(const char *name, const xstring &want, int line)
{
   xstring got;
   read_file(xstring::format("root/%s", name), got);
   check_bytes(name, got.get(), got.length(), want, line);
}
#define CHECK_ROOT(name, want) check_root(name, want, __LINE__)

static void fish_files(xstring &old, size_t old_size, size_t local_size, const char *remote = "root/f")
{
   old_data(old, old_size);
   write_file(remote, old);
   xstring local;
   local_data(local, local_size);
   write_file("f", local);
}

static void test_fish_resumed(const char *command, const char *remote)
{
   new_case(xstring::format("fish %s", command));
   make_fish_server("exec /bin/sh");
   CHECK(mkdir(in_work("root/t"), 0755) == 0);
   CHECK(mkdir(in_work("src"), 0755) == 0);
   xstring old, want, local;
   fish_files(old, OLD, SIZE, xstring::format("root/%s", remote));
   local_data(local, SIZE);
   write_file("src/f", local);
   CHECK_OK(run_fish(command));
   resumed_data(want, OLD, SIZE);
   CHECK_ROOT(remote, want);
}

// The connection ends in the middle of a resumed upload, and there is no other:
// nothing of what was there is gone.
static void test_fish_cut()
{
   new_case("fish put -c, connection lost");
   xstring run;
   run.setf("if [ ! -e \"%s/mark\" ]; then : > \"%s/mark\"; \"%s\" --limit 250000 | /bin/sh; else exit 1; fi",
            work_dir.get(), work_dir.get(), self_path);
   make_fish_server(run);
   xstring old, all;
   fish_files(old, DROP, BIG);
   CHECK_FAILS(run_fish("set net:max-retries 2; put -c f"));
   xstring got;
   read_file("root/f", got);
   resumed_data(all, DROP, BIG);
   CHECK(got.length() > DROP);   // something was appended
   CHECK(got.length() <= all.length() && difference(got.get(), got.length(), all) == got.length());
   if(got.length() <= DROP || difference(got.get(), got.length(), all) != got.length())
      fprintf(stderr, "%zu bytes, the first difference at %zu\n", got.length(),
              difference(got.get(), got.length(), all));
}

static void test_fish_retry(bool resume)
{
   new_case(resume ? "fish put -c, lost and resumed" : "fish put, lost and repeated");
   xstring run;
   run.setf("if [ ! -e \"%s/mark\" ]; then : > \"%s/mark\"; \"%s\" --limit 250000 | /bin/sh; else exec /bin/sh; fi",
            work_dir.get(), work_dir.get(), self_path);
   make_fish_server(run);
   xstring old, want;
   fish_files(old, DROP, BIG);
   CHECK_OK(run_fish(resume ? SMALL_BUFFER "put -c f" : SMALL_BUFFER "put f"));
   if(resume)
      resumed_data(want, DROP, BIG);
   else
      local_data(want, BIG);
   CHECK_ROOT("f", want);
}

// The server does not find the file as long as the position says.
static void test_fish_refused()
{
   new_case("fish put -c, another size");
   make_fish_server("exec /bin/sh");
   make_tool("wc", "echo 1");
   xstring old;
   fish_files(old, OLD, SIZE);
   CHECK_FAILS(run_fish("put -c f"));
   CHECK_ROOT("f", old);
   CHECK_SAID("cannot resume the upload");
}

// The server writes less than it gets.
static void test_fish_short_write()
{
   new_case("fish put -c, short write");
   make_fish_server("exec /bin/sh");
   // ("head -c 1" is how the command looks for a head which knows "-c")
   make_tool("head", "[ \"$2\" = 1 ] && exec /usr/bin/head \"$@\"\n"
                     "/usr/bin/head \"$@\" | { /usr/bin/head -c 100; /bin/cat > /dev/null; }");
   xstring old, all, want;
   fish_files(old, OLD, SIZE);
   CHECK_FAILS(run_fish("put -c f"));
   resumed_data(all, OLD, SIZE);
   want.nset(all.get(), static_cast<int>(OLD + 100));
   CHECK_ROOT("f", want);
   CHECK_SAID("the server has not written all of the file");
}

// A server whose "head" cannot count: the command goes on with "dd".
static void test_fish_dd()
{
   new_case("fish put -c, without head -c");
   make_fish_server("exec /bin/sh");
   make_tool("head", "[ \"$1\" = -c ] && exit 1\nexec /usr/bin/head \"$@\"");
   xstring old, all;
   fish_files(old, OLD, SIZE);
   CHECK_OK(run_fish("put -c f"));
   resumed_data(all, OLD, SIZE);
   CHECK_ROOT("f", all);
}

// The same with an upload from 0, and a name with a space.
static void test_fish_dd_whole()
{
   new_case("fish put, without head -c, a name with a space");
   make_fish_server("exec /bin/sh");
   make_tool("head", "[ \"$1\" = -c ] && exit 1\nexec /usr/bin/head \"$@\"");
   xstring local;
   local_data(local, SIZE);
   write_file("f", local);
   CHECK_OK(run_fish("put f -o \"a b\""));
   CHECK_ROOT("a b", local);
   CHECK(access(in_work("root/a"), F_OK) != 0);
   CHECK(access(in_work("root/b"), F_OK) != 0);
}

// The same, and the server's shell writes the "1" of the question about
// "head -c" only after "head" has gone: what the shell says about that is no
// part of the upload. (The function makes the order certain.)
static const char SLOW_QUESTION[] =
   "{ echo 'echo() { [ \"$1\" = 1 ] && sleep 0.2; command echo \"$@\"; }'; exec cat; } | /bin/sh";

static void test_fish_dd_slow_question(bool resume)
{
   new_case(resume ? "fish put -c, the question about head -c is answered late"
                   : "fish put, the question about head -c is answered late");
   make_fish_server(SLOW_QUESTION);
   make_tool("head", "[ \"$1\" = -c ] && exit 1\nexec /usr/bin/head \"$@\"");
   xstring old, want;
   fish_files(old, OLD, SIZE);
   CHECK_OK(run_fish(resume ? "put -c f" : "put f"));
   if(resume)
      resumed_data(want, OLD, SIZE);
   else
      local_data(want, SIZE);
   CHECK_ROOT("f", want);
}

// Every connection is lost in the middle of the upload, and an upload from 0
// is all that can be done.
static void test_fish_every_upload_lost()
{
   new_case("fish every upload lost");
   xstring run;
   run.setf("echo x >> \"%s/count\"; \"%s\" --limit 250000 | /bin/sh", work_dir.get(), self_path);
   make_fish_server(run);
   xstring local;
   local_data(local, BIG);
   write_file("f", local);
   CHECK_FAILS(run_fish(SMALL_BUFFER "put f"));
   CHECK_SAID("max-retries exceeded");
   xstring count;
   read_file("count", count);
   CHECK(count_of(count, "x") == 4);
}

// --------------------------------------------------------------------------
// "cat" with cmd:fail-exit: it ends after an error, too.

// The files are read from the directory lftp runs in; "nothing" is none.
static void test_cat_error(const char *name, const char *set, const char *files, const char *want,
                           bool to_file)
{
   new_case(name);
   xstring a, b;
   a.set("first file\n");
   b.set("second file\n");
   write_file("a", a);
   write_file("b", b);
   xstring cmd;
   cmd.setf("%sopen file://%s; cat %s%s", set, work_dir.get(), files, to_file ? " >got" : "");
   const double limit = time_limit;
   time_limit = 20;
   CHECK_FAILS(run_lftp(cmd));
   time_limit = limit;
   xstring got;
   read_file(to_file ? "got" : "out", got);
   CHECK(got.eq(want));
   if(!got.eq(want))
      fprintf(stderr, "  got \"%s\"\n", got.get());
   CHECK_SAID("nothing");
}

static void test_cat_errors()
{
   const char *const fail_exit = "set cmd:fail-exit yes; ";
   test_cat_error("cat, fail-exit, a missing file", fail_exit, "a nothing b", "first file\n", false);
   test_cat_error("cat, fail-exit, a missing file, into a file", fail_exit, "a nothing b", "first file\n", true);
   test_cat_error("cat, fail-exit, the only file is missing", fail_exit, "nothing", "", false);
   test_cat_error("cat, fail-exit, the last file is missing, into a file", fail_exit, "a nothing", "first file\n",
                  true);
   // without the setting the files after the error are read, too
   test_cat_error("cat, a missing file", "", "a nothing b", "first file\nsecond file\n", false);
}

// --------------------------------------------------------------------------
// The command which takes the output ends before all of it has come.
static void test_cat_closed_output(const char *set)
{
   new_case(xstring::format("cat into head, %s", set));
   xstring big;
   local_data(big, 4000000);
   write_file("big", big);
   xstring cmd;
   cmd.setf("%sopen file://%s; cat big | head -c 5 >got", set, work_dir.get());
   const double limit = time_limit;
   time_limit = 20;
   CHECK(run_lftp(cmd) != 1000);
   time_limit = limit;
   // lftp need not wait for `head`: it may not have written all of it yet
   xstring got;
   for(int i = 0; i < 500; i++) {
      read_file("got", got);
      if(got.length() >= 5)
         break;
      usleep(10000);
   }
   CHECK(got.length() == 5 && !memcmp(got.get(), big.get(), 5));
}

// --------------------------------------------------------------------------

// --limit N: passes the first N bytes of the input on, and ends.
static int pass_on(long long left)
{
   char buf[4096];
   while(left > 0) {
      ssize_t n = read(0, buf, left < static_cast<long long>(sizeof(buf)) ? left : sizeof(buf));
      if(n <= 0)
         break;
      for(ssize_t done = 0; done < n;) {
         ssize_t w = write(1, buf + done, n - done);
         if(w <= 0)
            return 1;
         done += w;
      }
      left -= n;
   }
   return 0;
}

// The modules of an uninstalled build are named relative to this directory, and
// lftp runs in another one.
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
   setenv("LFTP_MODULE_PATH", result.get(), 1);
}

int main(int argc, char **argv)
{
   private_home(argv);
   if(argc >= 3 && !strcmp(argv[1], "--limit"))
      return pass_on(atoll(argv[2]));
   if(argc < 1 || !realpath(argv[0], self_path)) {
      perror("realpath");
      return 1;
   }
   if(!realpath("../src/lftp", lftp_path)) {
      fprintf(stderr, "no lftp binary: ../src/lftp\n");
      return 1;
   }
   signal(SIGPIPE, SIG_IGN);

   char dir[] = "/tmp/upload-resume.XXXXXX";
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

   // in this process, before the path of the modules changes for lftp
   Log::global = new Log("debug");
   FileAccess::ClassInit();
   ResMgr::Set("ftp:ssl-allow", 0, "no");
   ResMgr::Set("file:charset", 0, "UTF-8");
   test_given_up();
   absolute_module_path();

   const char *const replies[] = { "501 REST refused", "502 REST not implemented" };
   for(int i = 0; i < 2; i++) {
      test_refused("put -c", "put -c f", replies[i]);
      test_refused("reput", "reput f", replies[i]);
      test_refused_mirror(replies[i]);
   }
   test_refused("put -c, no sync-mode", "set ftp:sync-mode no; put -c f", replies[0]);
   test_unknown_twice();
   test_stor_refused("550 REST not allowed here");
   test_stor_refused("451 Append/Restart not permitted, try again");
   test_no_rest_stor();
   test_honoured("put -c", "put -c f", "");
   test_honoured("reput", "reput f", "");
   test_honoured("put -c", "put -c f", "set ftp:sync-mode no; ");
   test_honoured("put -c", "put -c f", "set ftp:passive-mode no; ");
   test_ignored();
   test_retry("put", "put f", false, false, false);
   test_retry("put, REST refused then", "put f", true, false, false);
   test_retry("put, STOR refused then", "put f", false, true, false);
   test_retry("put, REST ignored then", "put f", false, false, true);
   test_retry("put -c", "put -c f", false, false, false);
   test_retry("put -c, REST refused then", "put -c f", true, false, false);
   test_retry_after_end();
   test_retry_size_unknown();
   test_hidden(3000000);
   test_hidden(5000000);
   test_hidden_unsent();
   test_retry_read_ahead(true);
   test_retry_read_ahead(false);
   test_lost_at_stor();
   test_lost_without_150();
   test_every_upload_lost_but_resumed();
   test_every_upload_lost(false);
   test_every_upload_lost(true);
   test_pipe_short(1000);
   test_pipe_short(5000);
   test_pipe_long(1000, 10000);
   test_pipe_long(5000, 10000);
   test_pipe_long(5000, 400000);   // more than lftp holds of it at once
   test_no_length_source(1000);
   test_no_length_source(5000);

   test_fxp_resumed("");
   test_fxp_resumed("set ftp:use-fxp no; ");
   test_fxp_target("refuses REST");
   test_fxp_target("refuses STOR");
   test_fxp_target("ignores REST");
   test_fxp_source("");
   test_fxp_source("set ftp:use-fxp no; ");
   test_fxp_retry_no_rest_stor();
   const char *const before[] = { "source refuses PORT", "target refuses PASV", "both refuse PORT" };
   for(int i = 0; i < 3; i++) {
      test_copy_before_stor(before[i], LONG_OLD);      // shorter than the source
      test_copy_before_stor(before[i], 60000);         // and longer
   }
   test_copy_lost(false, 100000);
   test_copy_lost(true, 100000);
   test_copy_lost(true, 700000);

   test_http_resume("put -c f", false);
   test_http_resume("reput f", false);
   test_http_resume("put -c f", true);
   test_http_complete();
   test_http_retry();
   test_http_every_put_lost();

   test_fish_resumed("put -c f", "f");
   test_fish_resumed("reput f", "f");
   test_fish_resumed("mirror -R -c --ignore-time src t", "t/f");
   test_fish_resumed("put -c f -o \"a b*\"", "a b*");
   test_fish_cut();
   test_fish_retry(false);
   test_fish_retry(true);
   test_fish_refused();
   test_fish_short_write();
   test_fish_dd();
   test_fish_dd_whole();
   test_fish_dd_slow_question(false);
   test_fish_dd_slow_question(true);
   test_fish_every_upload_lost();

   test_cat_errors();
   test_cat_closed_output("");
   test_cat_closed_output("set cmd:fail-exit yes; ");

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
