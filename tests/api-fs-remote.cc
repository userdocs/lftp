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
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "lftp/api.h"
#include "api/ApiContext.h"
#include "api/ApiPolicy.h"
#include "api/ApiText.h"
#include "api/BookmarkAliasCacheService.h"
#include "api/FilesystemService.h"
#include "api/FsOperation.h"
#include "api/RemoteFsBackend.h"
#include "api/SessionSlotService.h"
#include "FileAccess.h"
#include "GetFileInfo.h"
#include "HttpAuth.h"
#include "LsCache.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "ArgV.h"
#include "FileSet.h"
#include "Http.h"
#include "bookmark.h"
#include "misc.h"
#include "url.h"
#include "xarray.h"
#include "xstring.h"
#include "api-mock-ftp.h"
#include "private-home.h"

char *program_name;

using namespace lftp_api;

static const char *S(const xstring_c &s)
{
   return s.get() ? s.get() : "";
}

static char g_self[PATH_MAX];       // this program, for the SFTP mock
static char g_sftp_log[PATH_MAX];   // the log file of the SFTP mock now in use, for failures

// The whole file at `path` appended to `text` (nothing when it cannot be read).
static void read_text(const char *path, xstring &text)
{
   text.set("");
   int fd = open(path, O_RDONLY);
   if(fd < 0)
      return;
   char buf[256];
   ssize_t n;
   while((n = read(fd, buf, sizeof(buf))) > 0)
      text.append(buf, static_cast<size_t>(n));
   (void)close(fd);
}

static void show_logs()
{
   (void)fprintf(stderr, "server log:\n%s\n", g_mock_log && g_mock_log->get() ? g_mock_log->get() : "(none)");
   if(!g_sftp_log[0])
      return;
   xstring text;
   read_text(g_sftp_log, text);
   (void)fprintf(stderr, "sftp log:\n%s\n", text.get() ? text.get() : "");
}

// like assert(!strcmp(a, b)) but shows both values and the server logs when it fails
#define CHECK_EQ(actual, expected) \
   do { \
      const char *a_ = (actual); \
      const char *b_ = (expected); \
      if(strcmp(a_, b_) != 0) { \
         (void)fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, a_, b_); \
         show_logs(); \
         abort(); \
      } \
   } while(0)

// assert() that shows the server logs when it fails
#define CHECK(cond) \
   do { \
      if(!(cond)) { \
         (void)fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
         show_logs(); \
         abort(); \
      } \
   } while(0)

struct Dirs {
   xstring root;
   Dirs()
   {
      char tmpl[] = "/tmp/lftp-api-rem-XXXXXX";
      char *dir = mkdtemp(tmpl);
      assert(dir != 0);
      char *canon = realpath(dir, 0);
      assert(canon != 0);
      root.set(canon);
      free(canon);
   }
   ~Dirs()
   {
      // the sandbox only holds files this test made
      remove_tree(root);
   }
   static void remove_tree(const char *path)
   {
      DIR *d = opendir(path);
      if(d) {
         struct dirent *e;
         while((e = readdir(d)) != 0) {
            if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
               continue;
            xstring child;
            child.setf("%s/%s", path, e->d_name);
            struct stat st;
            if(lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
               remove_tree(child);
            else
               (void)unlink(child);
         }
         closedir(d);
         (void)rmdir(path);
      }
   }
   const char *sub(const char *rel) const
   {
      return xstring::get_tmp(root.get()).append('/').append(rel).get();
   }
};

static void write_file(const char *path, const char *content)
{
   FILE *f = fopen(path, "w");
   assert(f != 0);
   if(fputs(content, f) < 0 || fclose(f) != 0)
      abort();
}

// The servers a test runs; any may be absent.
struct Servers {
   MockFtpServer *ftp;
   MockHttpServer *http;
   MockHttpServer *http2;
   Servers() : ftp(0), http(0), http2(0) {}
   void Step()
   {
      if(ftp)
         ftp->Step();
      if(http)
         http->Step();
      if(http2)
         http2->Step();
   }
};

struct RemoteFixture {
   ApiPolicy policy;
   BookmarkAliasCacheService bm;
   SessionSlotService sessions;
   FilesystemService fs;
   Servers servers;

   RemoteFixture() : bm(policy), sessions(policy, bm), fs(policy, sessions) { policy.Seal(); }
};

static const int PUMP_LIMIT = 20000;   // x 300us: a hard 6s+ bound per wait

static void pump(RemoteFixture &f)
{
   f.servers.Step();
   SMTask::Schedule();
   f.sessions.TickVerifications();
   f.fs.TickOperations();
   SMTask::CollectGarbage();
   f.servers.Step();
   usleep(300);
}

static void fail_wait(const char *what)
{
   (void)fprintf(stderr, "api-fs-remote: timed out waiting for %s\n", what);
   show_logs();
   abort();
}

static void wait_ready(RemoteFixture &f, const char *id)
{
   xstring sid(id);
   for(int i = 0; i < PUMP_LIMIT; i++) {
      pump(f);
      ApiSessionInfo cur;
      assert(f.sessions.GetSession(sid, &cur).ok());
      if(cur.state == LFTP_API_SESSION_READY)
         return;
      if(cur.state != LFTP_API_SESSION_VERIFYING) {
         (void)fprintf(stderr, "api-fs-remote: session %s is in state %d, error %d \"%s\"\n", S(cur.session_id),
                       static_cast<int>(cur.state), static_cast<int>(cur.last_error_code), S(cur.last_error));
         abort();
      }
   }
   fail_wait("session to become ready");
}

// Opens a session and waits until it is verified.
static void open_verified(RemoteFixture &f, const char *url, xstring &id)
{
   ApiSessionOpenParams p;
   p.url_or_host.set(url);
   p.verify = true;
   ApiSessionInfo info;
   ApiStatus st = f.sessions.OpenSession(p, &info);
   if(!st.ok()) {
      (void)fprintf(stderr, "api-fs-remote: cannot open %s: %d %s\n", url, static_cast<int>(st.code), S(st.message));
      abort();
   }
   id.set(S(info.session_id));
   wait_ready(f, id);
}

// Opens a verified SFTP or FISH session on a host name that no earlier test used:
// a connection that an earlier test left in the pool would be taken over, with its
// old directory and its old log file.
static void open_mock_verified(RemoteFixture &f, const char *scheme, xstring &id)
{
   static int serial = 0;
   xstring url;
   url.setf("%s://test:pw@mock%s%d", scheme, scheme, ++serial);
   open_verified(f, url, id);
}

// Opens a session without verifying it.
static void open_session(RemoteFixture &f, const char *url, xstring &id)
{
   ApiSessionOpenParams p;
   p.url_or_host.set(url);
   ApiSessionInfo info;
   ApiStatus st = f.sessions.OpenSession(p, &info);
   if(!st.ok()) {
      (void)fprintf(stderr, "api-fs-remote: cannot open %s: %d %s\n", url, static_cast<int>(st.code), S(st.message));
      abort();
   }
   id.set(S(info.session_id));
}

// ---------------------------------------------------------------------------
// Listing helpers
// ---------------------------------------------------------------------------

static lftp_api_fs_list_params_t list_params(const char *path, bool itself = false, bool refresh = false,
                                             bool exact = false)
{
   lftp_api_fs_list_params_t p;
   memset(&p, 0, sizeof(p));
   p.path = path;
   p.itself = itself ? 1 : 0;
   p.refresh = refresh ? 1 : 0;
   p.exact = exact ? 1 : 0;
   return p;
}

static ApiFsOperation wait_op(RemoteFixture &f, const char *op_id)
{
   ApiFsOperation op;
   xstring id(op_id);
   for(int i = 0; i < PUMP_LIMIT; i++) {
      assert(f.fs.GetOperation(id, &op).ok());
      if(op.state != LFTP_API_FS_RUNNING)
         return op;
      pump(f);
   }
   fail_wait("operation to end");
   return op;
}

// Starts a list, waits for the end and returns the record; the id is copied to op_id.
static ApiFsOperation run_list(RemoteFixture &f, const char *sid, const lftp_api_fs_list_params_t &p, xstring &op_id)
{
   ApiFsOperation op;
   ApiStatus st = f.fs.StartList(sid, p, &op);
   if(!st.ok()) {
      (void)fprintf(stderr, "api-fs-remote: StartList failed: %d %s\n", static_cast<int>(st.code), S(st.message));
      abort();
   }
   op_id.set(S(op.op_id));
   return wait_op(f, op_id);
}

static xarray_p<ApiFsEntry> &entry_scratch()
{
   // Function-local static: clang-analyzer reports a false VirtualCall positive
   // when a populated local xarray_p is destroyed (see api-fs-local.cc).
   static xarray_p<ApiFsEntry> list;
   list.truncate();
   return list;
}

static xarray_p<ApiFsEntry> &fetch_entries(RemoteFixture &f, const char *op_id)
{
   xarray_p<ApiFsEntry> &list = entry_scratch();
   assert(f.fs.GetEntries(op_id, 0, 0, list).ok());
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

static bool entry_contains(const ApiFsEntry &e, const char *needle)
{
   return strstr(S(e.name), needle) || strstr(S(e.path), needle) || strstr(S(e.user), needle)
       || strstr(S(e.group), needle) || strstr(S(e.link_target), needle);
}

static bool any_entry_contains(xarray_p<ApiFsEntry> &list, const char *needle)
{
   for(int i = 0; i < list.count(); i++) {
      if(entry_contains(*list[i], needle))
         return true;
   }
   return false;
}

static xarray_p<ApiFsItemError> &error_scratch()
{
   static xarray_p<ApiFsItemError> list;
   list.truncate();
   return list;
}

static int pool_count()
{
   int n = 0;
   for(int i = 0; i < SessionPool::PoolCapacity(); i++) {
      if(SessionPool::PeekSession(i))
         n++;
   }
   return n;
}

static int cache_entries()
{
   long bytes = 0, max_bytes = 0;
   int count = 0;
   bool enabled = false;
   FileAccess::cache->GetStats(&bytes, &count, &max_bytes, &enabled);
   return count;
}

static void pump_n(RemoteFixture &f, int n)
{
   for(int i = 0; i < n; i++)
      pump(f);
}

static long now_ms()
{
   struct timespec ts;
   (void)clock_gettime(CLOCK_MONOTONIC, &ts);
   return static_cast<long>(ts.tv_sec) * 1000 + static_cast<long>(ts.tv_nsec / 1000000);
}

// A timeout for an operation that must end by timing out: long enough, whatever
// the speed of the machine, for the same operation to have reached the stalled
// server, which the cases that do not time out have measured (`reach_ms`).
static long stall_timeout_ms(long reach_ms)
{
   const long t = 4 * reach_ms;
   return t < 400 ? 400 : t;
}

// True when a line of the server's log is the command `verb` (the log has "cN COMMAND ...").
static bool ftp_command(const MockFtpServer &srv, const char *verb)
{
   const size_t n = strlen(verb);
   const char *p = srv.log.get() ? srv.log.get() : "";
   while(*p) {
      if(*p == 'c') {
         const char *q = p + 1;
         while(*q >= '0' && *q <= '9')
            q++;
         if(q > p + 1 && *q == ' ' && !strncasecmp(q + 1, verb, n) && (q[1 + n] == ' ' || q[1 + n] == '\n'))
            return true;
      }
      p = strchr(p, '\n');
      if(!p)
         break;
      p++;
   }
   return false;
}

// Pumps until the server has seen `needle`.
static void wait_log(RemoteFixture &f, const MockFtpServer &srv, const char *needle)
{
   for(int i = 0; i < PUMP_LIMIT; i++) {
      if(srv.Saw(needle))
         return;
      pump(f);
   }
   fail_wait(needle);
}

static void wait_http_log(RemoteFixture &f, const MockHttpServer &srv, const char *needle)
{
   for(int i = 0; i < PUMP_LIMIT; i++) {
      if(srv.Saw(needle))
         return;
      pump(f);
   }
   fail_wait(needle);
}

static void ftp_url(const MockFtpServer &srv, const char *user, const char *pass, xstring &url)
{
   url.setf("ftp://%s:%s@127.0.0.1:%d/", user, pass, srv.Port());
}

static void ftp_tree(MockFtpServer &srv)
{
   srv.tree.AddFile("/home/alice/a.txt", "hello", 0640);
   srv.tree.AddFile("/home/alice/b.txt", "hello world");
   srv.tree.AddDir("/home/alice/dir");
   srv.tree.AddFile("/home/alice/dir/inner", "xy");
   srv.tree.AddLink("/home/alice/link", "a.txt");
}

// ---------------------------------------------------------------------------
// FTP
// ---------------------------------------------------------------------------

static void test_ftp_list()
{
   MockFtpServer srv;
   ftp_tree(srv);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid, id;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);

   ApiFsOperation done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   CHECK(done.entry_count == 5 && done.truncated == 0);
   xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
   static const char *const expected[] = { "a.txt", "b.txt", "dir", "link", "pub" };
   for(int i = 0; i < 5; i++) {
      CHECK(!strcmp(S(list[i]->name), expected[i]));
      CHECK(!strcmp(S(list[i]->path), expected[i]) && list[i]->operable && list[i]->depth == 0);
   }
   const ApiFsEntry *e = find_entry(list, "a.txt");
   CHECK(e->type == LFTP_API_FS_TYPE_FILE && e->has_size && e->size == 5);
   CHECK(e->has_mode && e->mode == 0640 && e->has_mtime && e->mtime > 1500000000);
   CHECK(!strcmp(S(e->user), "owner") && !strcmp(S(e->group), "group"));
   CHECK(find_entry(list, "dir")->type == LFTP_API_FS_TYPE_DIRECTORY);
   e = find_entry(list, "link");
   CHECK(e->type == LFTP_API_FS_TYPE_SYMLINK && !strcmp(S(e->link_target), "a.txt"));

   // A second list comes from the cache; a refresh asks the server again.
   CHECK(srv.Count("LIST") == 1 && !srv.Saw("MDTM") && !srv.Saw("SIZE"));
   done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 5);
   CHECK(srv.Count("LIST") == 1);
   done = run_list(f, sid, list_params(0, false, true), id);
   CHECK(done.state == LFTP_API_FS_DONE && srv.Count("LIST") == 2);
   CHECK(!srv.Saw("MDTM") && !srv.Saw("SIZE"));

   // exact: the time of each entry that is not a link is asked for (core does it
   // for directories too); the answer replaces the day-only time of the listing
   done = run_list(f, sid, list_params(0, false, true, true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 5);
   CHECK(srv.Count("MDTM") == 4 && srv.Saw("MDTM a.txt") && srv.Saw("MDTM b.txt") && !srv.Saw("MDTM link"));
   e = find_entry(fetch_entries(f, id), "b.txt");
   CHECK(e->has_mtime && e->mtime == 1577836800 && e->mtime_precision == 0);

   // itself: the directory as one entry; a file as one entry
   done = run_list(f, sid, list_params("dir", true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   e = fetch_entries(f, id)[0];
   CHECK(!strcmp(S(e->name), "dir") && !strcmp(S(e->path), "dir") && e->type == LFTP_API_FS_TYPE_DIRECTORY);
   done = run_list(f, sid, list_params("dir"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   e = fetch_entries(f, id)[0];
   CHECK(!strcmp(S(e->name), "inner") && !strcmp(S(e->path), "dir/inner") && e->size == 2);
   done = run_list(f, sid, list_params("a.txt"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   CHECK(!strcmp(S(fetch_entries(f, id)[0]->path), "a.txt"));

   // the start entry of an itself list is named whatever the server calls it ("." or
   // "/"), and is still an operand: its path is what was typed
   done = run_list(f, sid, list_params("/", true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   e = fetch_entries(f, id)[0];
   CHECK(e->operable && !strcmp(S(e->path), "/") && e->type == LFTP_API_FS_TYPE_DIRECTORY);
   done = run_list(f, sid, list_params(0, true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   e = fetch_entries(f, id)[0];
   CHECK(e->operable && !strcmp(S(e->path), ".") && e->type == LFTP_API_FS_TYPE_DIRECTORY);

   // a missing path
   done = run_list(f, sid, list_params("nope"), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
   CHECK(S(done.error_message)[0] != 0 && done.entry_count == 0);
}

// The password of the session never reaches an error text.
static void test_ftp_error_hides_the_password()
{
   MockFtpServer srv;
   ftp_tree(srv);
   srv.echo_password = true;
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid, id;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
   ApiFsOperation done = run_list(f, sid, list_params("nope"), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
   CHECK(srv.Saw("goodpass"));   // the server did say it
   CHECK(strstr(S(done.error_message), "goodpass") == 0);
   CHECK(strstr(S(done.error_message), "***") != 0);
   xarray_p<ApiFsItemError> &errors = error_scratch();
   assert(f.fs.GetItemErrors(id, errors).ok());
   for(int i = 0; i < errors.count(); i++)
      CHECK(strstr(S(errors[i]->message), "goodpass") == 0);
}

// Three lists cause one login; a new login makes the next list log in again.
static void test_connection_reuse()
{
   MockFtpServer srv;
   ftp_tree(srv);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid, id;
   ftp_url(srv, "alice", "goodpass", url);
   const int tasks_before = SMTask::TaskCount();
   open_session(f, url, sid);
   const int tasks_session = SMTask::TaskCount();
   CHECK(f.fs.IdleWorkerCount() == 0);

   for(int i = 0; i < 3; i++) {
      ApiFsOperation done = run_list(f, sid, list_params(0, false, true), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 5);
   }
   CHECK(srv.Count("LIST") == 3);
   CHECK(srv.Count("USER ") == 1 && srv.accepted == 1);
   CHECK(f.fs.IdleWorkerCount() == 1);   // one connection kept, not one per list
   CHECK(srv.OpenClients() == 1);

   // Logging in again: the owner of the session drops the idle connection.
   assert(f.sessions.LoginSession(sid, "alice", "goodpass", false, 0).ok());
   f.fs.ReleaseSession(sid, true);
   CHECK(f.fs.IdleWorkerCount() == 0);
   pump_n(f, 50);
   CHECK(srv.OpenClients() == 0);
   ApiFsOperation done = run_list(f, sid, list_params(0, false, true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 5);
   CHECK(srv.Count("USER ") == 2 && srv.accepted == 2);

   // Closing the session and releasing its connection leaves nothing behind.
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
   CHECK(f.fs.IdleWorkerCount() == 0);
   pump_n(f, 50);
   CHECK(srv.OpenClients() == 0 && cache_entries() == 0);
   SMTask::CollectGarbage();
   CHECK(SMTask::TaskCount() <= tasks_session);
   CHECK(SMTask::TaskCount() <= tasks_before + 1);
}

// ---------------------------------------------------------------------------
// The context's wiring of the service (design D1)
// ---------------------------------------------------------------------------

// Lists the session's directory to the end, with the context doing the stepping.
static void ctx_list(ApiContext &ctx, Servers &servers, const char *sid)
{
   ApiFsOperation op;
   assert(ctx.Filesystem().StartList(sid, list_params(0, false, true), &op).ok());
   xstring id(S(op.op_id));
   for(int i = 0; i < PUMP_LIMIT; i++) {
      assert(ctx.Filesystem().GetOperation(id, &op).ok());
      if(op.state != LFTP_API_FS_RUNNING) {
         CHECK(op.state == LFTP_API_FS_DONE);
         assert(ctx.Filesystem().ReleaseOperation(id).ok());
         return;
      }
      servers.Step();
      (void)ctx.Step();
      servers.Step();
      usleep(300);
   }
   fail_wait("operation to end");
}

static void ctx_open(ApiContext &ctx, const char *url, xstring &id)
{
   ApiSessionOpenParams p;
   p.url_or_host.set(url);
   ApiSessionInfo info;
   assert(ctx.OpenSession(p, &info).ok());
   id.set(S(info.session_id));
}

static void quiet(MockFtpServer &srv)
{
   for(int i = 0; i < 100; i++) {
      SMTask::Schedule();
      SMTask::CollectGarbage();
      srv.Step();
      usleep(300);
   }
}

// The session calls that end an identity, and disconnect_idle, drop the idle
// connection that the operations of a session left; a refused call does not.
static void test_context_releases_workers()
{
   MockFtpServer srv;
   ftp_tree(srv);
   Servers servers;
   servers.ftp = &srv;
   xstring url, one, two;
   ftp_url(srv, "alice", "goodpass", url);
   const int tasks_before = SMTask::TaskCount();
   const int pooled = pool_count();
   {
      ApiContext ctx;
      FilesystemService &fs = ctx.Filesystem();
      ctx_open(ctx, url, one);
      ctx_open(ctx, url, two);
      ctx_list(ctx, servers, one);
      CHECK(fs.IdleWorkerCount() == 1);
      ctx_list(ctx, servers, two);
      CHECK(fs.IdleWorkerCount() == 2);

      // refused calls
      ApiSessionInfo info;
      CHECK(!ctx.LoginSession(one, "alice", 0, false, &info).ok());
      CHECK(!ctx.DisconnectIdleSession("nosuch", false).ok());
      CHECK(!ctx.CloseSession("nosuch", true).ok());
      CHECK(fs.IdleWorkerCount() == 2);

      assert(ctx.DisconnectIdleSession(one, false).ok());
      CHECK(fs.IdleWorkerCount() == 1);
      ctx_list(ctx, servers, one);
      CHECK(fs.IdleWorkerCount() == 2);
      assert(ctx.DisconnectIdleSession(0, true).ok());
      CHECK(fs.IdleWorkerCount() == 0);

      ctx_list(ctx, servers, one);
      ctx_list(ctx, servers, two);
      CHECK(fs.IdleWorkerCount() == 2);
      // the id may be a field of the record the call rewrites
      assert(ctx.Sessions().GetSession(one, &info).ok());
      assert(ctx.LoginSession(info.session_id, "alice", "goodpass", false, &info).ok());
      CHECK(fs.IdleWorkerCount() == 1);
      ctx_list(ctx, servers, one);
      CHECK(fs.IdleWorkerCount() == 2);
      assert(ctx.AnonymousLoginSession(one, false, &info).ok());
      CHECK(fs.IdleWorkerCount() == 1);
      assert(ctx.CloseSession(two, true).ok());
      CHECK(fs.IdleWorkerCount() == 0);
      CHECK(pool_count() == pooled);
      quiet(srv);
      CHECK(srv.OpenClients() == 0);

      // the context goes with an idle connection and a running operation (Review Focus 5)
      xstring three, four;
      ctx_open(ctx, url, three);
      ctx_open(ctx, url, four);
      ctx_list(ctx, servers, three);
      CHECK(fs.IdleWorkerCount() == 1);
      ApiFsOperation op;
      assert(fs.StartList(four, list_params(0, false, true), &op).ok());
      (void)ctx.Step();
   }
   while(SMTask::CollectGarbage() > 0) {}
   quiet(srv);
   CHECK(srv.OpenClients() == 0);
   CHECK(SMTask::TaskCount() <= tasks_before + 1);
   FileAccess::cache->Flush();
}

// A session closed without ReleaseSession(): the operation ends on its own
// clone, and its connection is not kept for a session that is gone.
static void test_no_worker_for_a_closed_session()
{
   MockFtpServer srv;
   ftp_tree(srv);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid;
   ftp_url(srv, "alice", "goodpass", url);
   const int tasks_before = SMTask::TaskCount();
   const int pooled = pool_count();
   open_session(f, url, sid);
   ApiFsOperation op;
   assert(f.fs.StartList(sid, list_params(0, false, true), &op).ok());
   xstring id(S(op.op_id));
   assert(f.sessions.CloseSession(sid, true).ok());
   op = wait_op(f, id);
   CHECK(op.state == LFTP_API_FS_DONE && op.entry_count == 5);
   CHECK(f.fs.IdleWorkerCount() == 0);
   CHECK(pool_count() == pooled);
   pump_n(f, 50);
   CHECK(srv.OpenClients() == 0);
   assert(f.fs.ReleaseOperation(id).ok());
   FileAccess::cache->Flush();   // the listing was stored after the session had gone
   SMTask::CollectGarbage();
   CHECK(SMTask::TaskCount() <= tasks_before + 1);
}

// ---------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------

// The HTML index parser sets the length of a link's rest-of-line to what
// remove_tags() returns. An empty rest of line once gave 1 and wrote one byte
// past the buffer (AddressSanitizer saw it on the first index page).
static void test_remove_tags_length()
{
   static const struct { const char *in; int len; } cases[] = {
      { "", 0 }, { "a", 1 }, { "abc", 3 }, { "<x>", 0 }, { "abc<x>def", 6 }, { "<a href=\"x\">x</a>", 1 },
      { "a&nbsp;", 2 }, { "<", 1 }, { ">", 1 }, { "a<b", 3 }
   };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      xstring text;
      text.set(cases[i].in);
      const int n = remove_tags(text.get_non_const());
      if(n != cases[i].len || static_cast<int>(strlen(text.get())) != n) {
         (void)fprintf(stderr, "remove_tags(\"%s\") = %d, text \"%s\", expected %d\n", cases[i].in, n, text.get(),
                       cases[i].len);
         abort();
      }
   }
}

static void http_url(const MockHttpServer &srv, const char *userinfo, const char *path, xstring &url)
{
   url.setf("http://%s127.0.0.1:%d%s", userinfo, srv.Port(), path);
}

static void test_http_list()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a.txt", "hello");
   srv.tree.AddFile("/pub/b.bin", "0123456789");
   srv.tree.AddDir("/pub/sub");
   srv.tree.AddFile("/pub/sub/inner", "xy");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid, id;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);

   ApiFsOperation done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   CHECK(done.entry_count == 3);
   xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
   const ApiFsEntry *e = find_entry(list, "a.txt");
   CHECK(e && e->operable && !strcmp(S(e->path), "a.txt") && e->has_size && e->size == 5);
   CHECK(find_entry(list, "b.bin")->size == 10);
   CHECK(find_entry(list, "sub")->type == LFTP_API_FS_TYPE_DIRECTORY);
   // without exact the index is all that is read: no request per entry
   CHECK(!srv.Saw("HEAD /pub/a.txt") && !srv.Saw("HEAD /pub/b.bin") && !srv.Saw("HEAD /pub/sub"));
   done = run_list(f, sid, list_params("sub"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   CHECK(!strcmp(S(fetch_entries(f, id)[0]->path), "sub/inner"));
   done = run_list(f, sid, list_params("nope"), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
   // exact asks for each entry
   done = run_list(f, sid, list_params(0, false, true, true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 3);
   CHECK(srv.Saw("HEAD /pub/a.txt") && srv.Saw("HEAD /pub/b.bin"));
}

// Review focus 3: a redirect in a listing is data, never a connection.
static void test_http_redirect_stays_data()
{
   Dirs d;
   char sentinel_text[778];
   memset(sentinel_text, 'x', 777);
   sentinel_text[777] = 0;
   write_file(d.sub("sentinel"), sentinel_text);

   MockHttpServer srv, other;
   srv.tree.AddFile("/pub/plain", "abc");
   srv.tree.AddFile("/pub/to_file", "x");
   srv.tree.AddFile("/pub/to_other", "x");
   srv.tree.AddFile("/pub/loop", "x");
   srv.tree.AddFile("/pub/sub", "x");        // a link "sub" without its slash
   srv.tree.AddDir("/sub");
   srv.tree.AddFile("/sub/in_sub", "x");
   xstring loc;
   loc.setf("file://%s", d.sub("sentinel"));
   srv.AddRedirect("/pub/to_file", 302, loc);
   loc.setf("http://u:secret@127.0.0.1:%d/x", other.Port());
   srv.AddRedirect("/pub/to_other", 302, loc);
   srv.AddRedirect("/pub/loop", 302, "bm:loop");
   srv.AddRedirect("/pub/sub", 301, "/sub/");
   srv.tree.AddRaw("/pub", "bm:loop");   // an index link <a href="bm:loop">

   RemoteFixture f;
   f.servers.http = &srv;
   f.servers.http2 = &other;
   lftp_bookmarks.Add("loop", "bm:loop");   // a bookmark that names itself
   xstring url, sid, id;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   const int pooled = pool_count();

   ApiFsOperation done = run_list(f, sid, list_params(0, false, false, true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
   const ApiFsEntry *e = find_entry(list, "to_file");
   CHECK(e != 0);
   CHECK(!e->has_size || e->size != 777);
   CHECK(e->type == LFTP_API_FS_TYPE_REDIRECT);
   e = find_entry(list, "to_other");
   CHECK(e != 0 && e->type == LFTP_API_FS_TYPE_REDIRECT);
   CHECK(!any_entry_contains(list, "secret"));
   CHECK(other.accepted == 0);
   CHECK(find_entry(list, "loop") != 0);
   CHECK(find_entry(list, "plain") != 0);
   // "sub" has no slash in the index and answers 301 with a path: it resolves
   e = find_entry(list, "sub");
   CHECK(e != 0 && e->type == LFTP_API_FS_TYPE_DIRECTORY);
   CHECK(pool_count() == pooled);
   lftp_bookmarks.Remove("loop");
}

// Merging the HEAD answer of a redirect into the listing must keep the type:
// a redirect stays a redirect (its target redacted), a same-site redirect to a
// plain file is that file, also in the second, cached listing.
static void test_http_redirect_merge_keeps_type()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/plain", "abc");
   srv.tree.AddFile("/pub/own", "x");
   srv.tree.AddFile("/pub/foreign", "x");
   srv.tree.AddFile("/pub/chain", "x");
   srv.AddRedirect("/pub/own", 302, "/pub/plain");
   srv.AddRedirect("/pub/foreign", 302, "http://u:secret@other.test/x");
   srv.AddRedirect("/pub/chain", 302, "/hop");
   srv.AddRedirect("/hop", 302, "http://u:secret@other.test/y");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid, id;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   for(int pass = 0; pass < 2; pass++) {   // fresh, then from the cache
      ApiFsOperation done = run_list(f, sid, list_params(0, false, false, pass == 0), id);
      CHECK(done.state == LFTP_API_FS_DONE);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      const ApiFsEntry *e = find_entry(list, "chain");
      CHECK(e != 0 && e->type == LFTP_API_FS_TYPE_REDIRECT);
      e = find_entry(list, "foreign");
      CHECK(e != 0 && e->type == LFTP_API_FS_TYPE_REDIRECT);
      e = find_entry(list, "own");
      CHECK(e != 0 && e->type == LFTP_API_FS_TYPE_FILE);
      CHECK(!any_entry_contains(list, "secret"));
   }
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// The default port is the same as no port; another port is another site. The
// server is reached through a proxy, so the session names a host and no port.
static void redirect_port_case(const char *session_url, const char *same_a, const char *same_b)
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/r1", "x");
   srv.tree.AddFile("/pub/r2", "x");
   srv.tree.AddFile("/pub/r3", "x");
   srv.tree.AddDir("/sub");
   srv.tree.AddFile("/sub/in_sub", "x");
   srv.AddRedirect("/pub/r1", 301, same_a);
   srv.AddRedirect("/pub/r2", 302, same_b);
   srv.AddRedirect("/pub/r3", 302, "http://example.test:8080/sub/");
   xstring proxy;
   proxy.setf("127.0.0.1:%d", srv.Port());
   assert(ResMgr::Set("http:proxy", 0, proxy) == 0);
   {
      RemoteFixture f;
      f.servers.http = &srv;
      xstring sid, id;
      open_session(f, session_url, sid);
      ApiFsOperation done = run_list(f, sid, list_params(0, false, false, true), id);
      CHECK(done.state == LFTP_API_FS_DONE);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      CHECK(find_entry(list, "r1")->type == LFTP_API_FS_TYPE_DIRECTORY);
      CHECK(find_entry(list, "r2")->type == LFTP_API_FS_TYPE_DIRECTORY);
      CHECK(find_entry(list, "r3")->type == LFTP_API_FS_TYPE_REDIRECT);
      CHECK(!srv.Saw(":8080"));
   }
   assert(ResMgr::Set("http:proxy", 0, "") == 0);
}

static void test_http_redirect_default_port()
{
   redirect_port_case("http://example.test/pub/", "http://example.test:80/sub/", "http://example.test/sub/");
   redirect_port_case("http://example.test:80/pub/", "http://example.test/sub/", "http://EXAMPLE.test:80/sub/");
}

// Review focus 5: the answer to a redirect's HEAD is held back while the
// session is closed, the time runs out, or the context goes away.
static void held_redirect_case(int how)
{
   // how 0 measures how long the server takes to see the held HEAD; the timeout
   // of how 1 is a multiple of it, so that no machine is too slow for it
   static long reach_ms = 1;
   MockHttpServer srv;
   srv.tree.AddFile("/pub/sub", "x");
   srv.tree.AddDir("/sub");
   srv.AddRedirect("/pub/sub", 301, "/sub/");
   srv.HoldHead("/sub/");
   RemoteFixture *f = new RemoteFixture;
   f->servers.http = &srv;
   xstring url, sid, id;
   http_url(srv, "", "/pub/", url);
   open_session(*f, url, sid);
   lftp_api_fs_list_params_t p = list_params(0, false, false, true);
   if(how == 1)
      p.limits.timeout_ms = stall_timeout_ms(reach_ms);
   ApiFsOperation op;
   const long t0 = now_ms();
   assert(f->fs.StartList(sid, p, &op).ok());
   id.set(S(op.op_id));
   if(how == 1) {
      // the time is up whether or not the HEAD was seen: assume neither
      op = wait_op(*f, id);
      CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT);
   } else {
      wait_http_log(*f, srv, "HEAD /sub/");
      if(now_ms() - t0 > reach_ms)
         reach_ms = now_ms() - t0;
      pump_n(*f, 20);
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING);
      if(how == 0) {
         assert(f->sessions.CloseSession(sid, true).ok());
         f->fs.ReleaseSession(sid, true);
         assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      }
   }
   pump_n(*f, 20);
   delete f;   // how == 2: the context goes while the answer is held
   SMTask::CollectGarbage();
   srv.Release();
   srv.Step();
}

static void test_destroy_during_redirect()
{
   for(int how = 0; how < 3; how++)
      held_redirect_case(how);
}

// Review focus 6: the credentials of a session end with it.
static void test_http_credentials_end_with_the_session()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a.txt", "hello");
   srv.tree.AddFile("/pub/sub", "x");
   srv.tree.AddDir("/sub");
   srv.AddRedirect("/pub/sub", 301, "/sub/");
   srv.RequireAuth("alice", "right");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring right, wrong;
   MockHttpServer::BasicToken("alice", "right", right);
   MockHttpServer::BasicToken("alice", "wrong", wrong);
   xstring url, sid, id;
   http_url(srv, "alice:right@", "/pub/", url);
   open_session(f, url, sid);
   ApiFsOperation done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 2);
   CHECK(srv.Saw(right));
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
   pump_n(f, 20);

   const size_t mark = srv.log.length();
   http_url(srv, "alice:wrong@", "/pub/", url);
   open_session(f, url, sid);
   done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
   CHECK(strstr(srv.log.get() + mark, right.get()) == 0);
   CHECK(strstr(srv.log.get() + mark, " /pub/ HTTP") != 0 && strstr(srv.log.get() + mark, wrong.get()) != 0);
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);

   // after a listing with a relative redirect the pool has not grown
   http_url(srv, "alice:right@", "/pub/", url);
   open_session(f, url, sid);
   const int pooled = pool_count();
   done = run_list(f, sid, list_params(0, false, true, true), id);
   CHECK(done.state == LFTP_API_FS_DONE);
   CHECK(find_entry(fetch_entries(f, id), "sub")->type == LFTP_API_FS_TYPE_DIRECTORY);
   CHECK(pool_count() == pooled);
}

// ---------------------------------------------------------------------------
// SFTP and FISH through PtyShell
// ---------------------------------------------------------------------------

static void set_sftp_program(const char *mode, const char *log_path)
{
   xstring prog;
   if(log_path)
      prog.setf("'%s' --mock-sftp '%s,%s'", g_self, mode, log_path);
   else
      prog.setf("'%s' --mock-sftp '%s'", g_self, mode);
   assert(ResMgr::Set("sftp:connect-program", 0, prog) == 0);
   (void)snprintf(g_sftp_log, sizeof(g_sftp_log), "%s", log_path ? log_path : "");
}

static void set_fish_program(const char *script)
{
   assert(ResMgr::Set("fish:connect-program", 0, script) == 0);
}

// A script that runs a shell in `dir`, as ssh would on the remote side.
static void make_fish_script(const Dirs &d, const char *dir, xstring &script)
{
   script.set(d.sub("fish-server.sh"));
   xstring body;
   body.setf("#!/bin/sh\necho FISH:\ncd '%s' || exit 1\nexec /bin/sh\n", dir);
   write_file(script, body);
   assert(chmod(script, 0700) == 0);
}

static void test_sftp_open_and_list()
{
   Dirs d;
   set_sftp_program("plain", d.sub("sftp.log"));
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "sftp", sid);
   xstring text;
   read_text(d.sub("sftp.log"), text);
   CHECK(strstr(text.get(), "INIT") && strstr(text.get(), "REALPATH"));

   ApiFsOperation done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   CHECK(done.entry_count == 3);
   xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
   const ApiFsEntry *e = find_entry(list, "a.txt");
   CHECK(e && e->type == LFTP_API_FS_TYPE_FILE && e->has_size && e->size == 5 && e->has_mode && e->mode == 0644);
   CHECK(find_entry(list, "sub")->type == LFTP_API_FS_TYPE_DIRECTORY);
   e = find_entry(list, "link");
   CHECK(e->type == LFTP_API_FS_TYPE_SYMLINK && !strcmp(S(e->link_target), "a.txt"));
   done = run_list(f, sid, list_params("sub"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   CHECK(!strcmp(S(fetch_entries(f, id)[0]->path), "sub/inner.txt"));
   done = run_list(f, sid, list_params("nope"), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
   read_text(d.sub("sftp.log"), text);
   CHECK(strstr(text.get(), "OPENDIR") && strstr(text.get(), "READDIR"));
   CHECK(!strstr(text.get(), "REMOVE") && !strstr(text.get(), "RENAME") && !strstr(text.get(), "UNSUPPORTED"));
}

static void test_fish_open_and_list()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   write_file(d.sub("fish-root/a.txt"), "hello");
   assert(mkdir(d.sub("fish-root/sub"), 0700) == 0);
   write_file(d.sub("fish-root/sub/inner.txt"), "xy");
   xstring script;
   make_fish_script(d, d.sub("fish-root"), script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "fish", sid);

   ApiFsOperation done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   CHECK(done.entry_count == 2);
   xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
   const ApiFsEntry *e = find_entry(list, "a.txt");
   CHECK(e && e->type == LFTP_API_FS_TYPE_FILE && e->has_size && e->size == 5);
   CHECK(find_entry(list, "sub")->type == LFTP_API_FS_TYPE_DIRECTORY);
   done = run_list(f, sid, list_params("sub"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   CHECK(!strcmp(S(fetch_entries(f, id)[0]->path), "sub/inner.txt"));
   done = run_list(f, sid, list_params("nope"), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
}

// ---------------------------------------------------------------------------
// Names from servers and operands from clients
// ---------------------------------------------------------------------------

// Review focus 2: no name becomes a command.
static void test_hostile_names_stay_data()
{
   Dirs d;
   // SFTP
   set_sftp_program("hostile", d.sub("sftp.log"));
   {
      RemoteFixture f;
      xstring sid, id;
      open_mock_verified(f, "sftp", sid);
      ApiFsOperation done = run_list(f, sid, list_params(0), id);
      CHECK(done.state == LFTP_API_FS_DONE);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      const ApiFsEntry *e = find_entry(list, "a\nDELE x");
      CHECK(e != 0 && !e->operable && !strcmp(S(e->path), ""));
      e = find_entry(list, "~root");
      CHECK(e != 0 && e->operable && !strcmp(S(e->path), "./~root"));
      CHECK(find_entry(list, "../evil") == 0 && find_entry(list, "bad/name") == 0);
      CHECK(find_entry(list, "./~root") == 0);
      // the operand of a listed entry works
      done = run_list(f, sid, list_params("./~root"), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      CHECK(!strcmp(S(fetch_entries(f, id)[0]->name), "~root"));
      // a name that is a URL when typed bare gets "./" in front, so that its path
      // is a valid operand: list it again
      static const char *const url_like[][2] = { { "bm:x", "./bm:x" }, { "slot:y", "./slot:y" }, { "file:z", "./file:z" } };
      for(size_t i = 0; i < sizeof(url_like) / sizeof(url_like[0]); i++) {
         done = run_list(f, sid, list_params(0), id);
         CHECK(done.state == LFTP_API_FS_DONE);
         e = find_entry(fetch_entries(f, id), url_like[i][0]);
         CHECK(e != 0 && e->operable && !strcmp(S(e->path), url_like[i][1]));
         xstring operand;
         operand.set(S(e->path));
         done = run_list(f, sid, list_params(operand), id);
         CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
         CHECK(!strcmp(S(fetch_entries(f, id)[0]->name), url_like[i][0]));
      }
      // and a client operand with a newline is refused before anything starts
      ApiFsOperation none;
      CHECK(f.fs.StartList(sid, list_params("a\nDELE victim"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(S(none.op_id)[0] == 0);
   }
   xstring text;
   read_text(d.sub("sftp.log"), text);
   // the log is there (INIT is the first request), so the checks below can fail
   CHECK(strstr(text.get(), "INIT") != 0 && strstr(text.get(), "OPENDIR") != 0);
   CHECK(!strstr(text.get(), "REMOVE") && !strstr(text.get(), "victim"));

   // FTP
   {
      MockFtpServer srv;
      srv.tree.AddRaw("/home/alice", "../evil");
      srv.tree.AddRaw("/home/alice", "/etc/passwd");
      srv.tree.AddRaw("/home/alice", "a\rDELE x");   // a carriage return in the middle of a name
      srv.tree.AddRaw("/home/alice", "~tilde");
      srv.tree.AddFile("/home/alice/ok", "x");
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid, id;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      ApiFsOperation done = run_list(f, sid, list_params(0), id);
      CHECK(done.state == LFTP_API_FS_DONE);
      // pub, the CR name, ~tilde and ok: lftp's "ls -l" parser drops the names with a
      // slash, and they must not come back under another name
      CHECK(done.entry_count == 4);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      CHECK(!any_entry_contains(list, "evil") && !any_entry_contains(list, "passwd"));
      CHECK(find_entry(list, "../evil") == 0 && find_entry(list, "/etc/passwd") == 0);
      // were one passed on, it must be data that cannot be used as an operand
      const ApiFsEntry *e = find_entry(list, "../evil");
      CHECK(e == 0 || (!e->operable && !strcmp(S(e->path), "")));
      e = find_entry(list, "/etc/passwd");
      CHECK(e == 0 || (!e->operable && !strcmp(S(e->path), "")));
      e = find_entry(list, "a\rDELE x");
      CHECK(e != 0 && !e->operable && !strcmp(S(e->path), ""));
      e = find_entry(list, "~tilde");
      CHECK(e != 0 && e->operable && !strcmp(S(e->path), "./~tilde"));
      CHECK(find_entry(list, "ok")->operable);
      ApiFsOperation none;
      CHECK(f.fs.StartList(sid, list_params("a\nDELE victim"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(f.fs.StartList(sid, list_params("a\rb"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      pump_n(f, 50);
      CHECK(!srv.Saw("DELE") && !srv.Saw("victim"));
      // exact asks for the details of every entry, the CR name's too: the CR is
      // sent with the NUL that makes it part of the name, so no second command
      // follows it (the mock logs up to the NUL, and a bare CR would show "\rDELE")
      done = run_list(f, sid, list_params(0, false, true, true), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 4);
      CHECK(srv.Saw("MDTM ok"));
      CHECK(!ftp_command(srv, "DELE") && !srv.Saw("\rDELE") && !srv.Saw("victim"));
      CHECK(ftp_command(srv, "MDTM") && srv.Saw("MDTM a\r\n"));
   }

   // FISH
   {
      assert(mkdir(d.sub("fish-root"), 0700) == 0);
      write_file(d.sub("fish-root/victim"), "keep");
      xstring script;
      make_fish_script(d, d.sub("fish-root"), script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      ApiFsOperation none;
      CHECK(f.fs.StartList(sid, list_params("a\nrm victim"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(f.fs.StartList(sid, list_params("x;rm victim\n"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      pump_n(f, 50);
      struct stat st;
      CHECK(stat(d.sub("fish-root/victim"), &st) == 0);
   }
}

// ---------------------------------------------------------------------------
// Missing paths, hidden files, refused access
// ---------------------------------------------------------------------------

// A fake `ls` in front of the real one on the remote side of a FISH session:
// "ls -lLd NAME" (what core asks for a path no listing shows) prints `reply`;
// everything else goes to the real `ls`.
static void make_fish_script_with_ls(const Dirs &d, const char *dir_arg, const char *ls_body, xstring &script)
{
   xstring dir;   // Dirs::sub() returns a buffer that the next call may reuse
   dir.set(dir_arg);
   xstring bin;
   bin.set(d.sub("fake-bin"));
   assert(mkdir(bin, 0700) == 0);
   xstring ls;
   ls.setf("%s/ls", bin.get());
   write_file(ls, ls_body);
   assert(chmod(ls, 0700) == 0);
   script.set(d.sub("fish-server.sh"));
   xstring body;
   body.setf("#!/bin/sh\necho FISH:\ncd '%s' || exit 1\nPATH='%s':\"$PATH\"\nexport PATH\nexec /bin/sh\n", dir.get(),
             bin.get());
   write_file(script, body);
   assert(chmod(script, 0700) == 0);
}

// busybox, BSD and macOS answer a missing path with a message that is not an
// "ls -l" line, and some servers with nothing: neither may crash the client.
static void fish_missing_case(const char *ls_body)
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   write_file(d.sub("fish-root/a.txt"), "hello");
   xstring script;
   make_fish_script_with_ls(d, d.sub("fish-root"), ls_body, script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "fish", sid);
   ApiFsOperation done = run_list(f, sid, list_params("nope"), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
   CHECK(done.entry_count == 0);
   // the connection is still good
   done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   done = run_list(f, sid, list_params("a.txt"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
}

static void test_fish_missing_path_replies()
{
   fish_missing_case("#!/bin/sh\ncase \"$1\" in -lLd) echo \"ls: $2: No such file or directory\";; *) exec /bin/ls \"$@\";; esac\n");
   fish_missing_case("#!/bin/sh\ncase \"$1\" in -lLd) :;; *) exec /bin/ls \"$@\";; esac\n");
}

// A listed "./~name" can be listed again; it is never asked for as "~name", which
// FTP servers read as a home directory and HTTP as the resource /~name.
static void test_tilde_names_list_again()
{
   {
      MockFtpServer srv;
      srv.tree.AddFile("/home/alice/~tilde", "tt");
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid, id;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      ApiFsOperation done = run_list(f, sid, list_params(0), id);
      CHECK(done.state == LFTP_API_FS_DONE);
      const ApiFsEntry *e = find_entry(fetch_entries(f, id), "~tilde");
      CHECK(e != 0 && e->operable && !strcmp(S(e->path), "./~tilde"));
      done = run_list(f, sid, list_params("./~tilde"), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      e = fetch_entries(f, id)[0];
      CHECK(!strcmp(S(e->name), "~tilde") && e->has_size && e->size == 2);
      done = run_list(f, sid, list_params("./~tilde", false, true), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      CHECK(!strcmp(S(fetch_entries(f, id)[0]->name), "~tilde"));
      // found in the listing of its directory, so no per-file request was needed
      CHECK(!srv.Saw("MDTM") && !srv.Saw("SIZE"));
   }
   {
      MockHttpServer srv;
      srv.tree.AddFile("/pub/~bob", "12345");
      srv.tree.AddFile("/~bob", "123456789012");   // the decoy: another resource of another size
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid, id;
      http_url(srv, "", "/pub/", url);
      open_session(f, url, sid);
      // The index parser of core leaves out every link that starts with "~", so
      // the file is not in the listing of /pub/: it is found by asking for it. The
      // request names "./~bob" (this directory's file), not "~bob" (the resource
      // /~bob, the decoy).
      ApiFsOperation done;
      const ApiFsEntry *e = 0;
      for(int exact = 0; exact < 2; exact++) {
         done = run_list(f, sid, list_params("./~bob", false, true, exact != 0), id);
         CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
         e = fetch_entries(f, id)[0];
         CHECK(!strcmp(S(e->name), "~bob") && e->has_size && e->size == 5);
      }
      CHECK(!srv.Saw(" /~bob "));   // the decoy was never requested
   }
}

// A file that its directory's LIST hides is found without `exact`; a directory
// listing without `exact` asks for nothing per entry.
static void test_hidden_ftp_file()
{
   MockFtpServer srv;
   ftp_tree(srv);
   srv.tree.AddFile("/home/alice/.htaccess", "Options -Indexes");
   srv.tree.Find("/home/alice/.htaccess")->hidden = true;
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid, id;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);

   ApiFsOperation done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 5);
   CHECK(find_entry(fetch_entries(f, id), ".htaccess") == 0);
   CHECK(!srv.Saw("MDTM") && !srv.Saw("SIZE"));

   done = run_list(f, sid, list_params(".htaccess"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK && done.entry_count == 1);
   const ApiFsEntry *e = fetch_entries(f, id)[0];
   CHECK(!strcmp(S(e->name), ".htaccess") && e->operable && !strcmp(S(e->path), ".htaccess"));
   CHECK(e->has_mtime);
   CHECK(srv.Saw("MDTM .htaccess"));

   done = run_list(f, sid, list_params(".htaccess", false, true, true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   e = fetch_entries(f, id)[0];
   CHECK(e->has_size && e->size == 16 && e->has_mtime);
   // a name that is not there at all stays missing
   done = run_list(f, sid, list_params(".nothing"), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
}

// Refused access and failures of the server are not "not found".
static void test_access_errors()
{
   // HTTP
   {
      MockHttpServer srv;
      srv.tree.AddFile("/pub/a.txt", "hello");
      srv.tree.AddDir("/pub/forbid");     // the index is refused (GET only)
      srv.Fail("/pub/forbid", 403, true);
      srv.tree.AddDir("/pub/locked");     // everything is refused
      srv.Fail("/pub/locked", 403);
      srv.tree.AddDir("/pub/broken");
      srv.Fail("/pub/broken", 500);
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid, id;
      http_url(srv, "", "/pub/", url);
      open_session(f, url, sid);

      ApiFsOperation done = run_list(f, sid, list_params("nope"), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
      done = run_list(f, sid, list_params("locked"), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
      CHECK(strstr(S(done.error_message), "403") != 0);
      done = run_list(f, sid, list_params("broken"), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
      CHECK(strstr(S(done.error_message), "500") != 0);

      done = run_list(f, sid, list_params("forbid"), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
      CHECK(strstr(S(done.error_message), "403") != 0 && strstr(S(done.error_message), "[cached]") == 0);
      const int gets = srv.Count("GET /pub/forbid/");
      CHECK(gets >= 1);
      // the same refusal again comes from the cache, with the same code
      done = run_list(f, sid, list_params("forbid"), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
      CHECK(strstr(S(done.error_message), "[cached]") != 0);
      CHECK(srv.Count("GET /pub/forbid/") == gets);
   }
   // HTTP: the wrong password (401)
   {
      MockHttpServer srv;
      srv.tree.AddFile("/pub/a.txt", "hello");
      srv.RequireAuth("alice", "right");
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid, id;
      http_url(srv, "alice:wrong@", "/pub/", url);
      open_session(f, url, sid);
      ApiFsOperation done = run_list(f, sid, list_params(0), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
      CHECK(strstr(S(done.error_message), "401") != 0 && strstr(S(done.error_message), "wrong") == 0);
   }
   // SFTP: permission denied
   {
      Dirs d;
      set_sftp_program("denied", d.sub("sftp.log"));
      RemoteFixture f;
      xstring sid, id;
      open_mock_verified(f, "sftp", sid);
      ApiFsOperation done = run_list(f, sid, list_params("locked"), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
      CHECK(strstr(S(done.error_message), "ermission") != 0);
      done = run_list(f, sid, list_params("nope"), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
      done = run_list(f, sid, list_params(0), id);
      CHECK(done.state == LFTP_API_FS_DONE);
   }
   // FTP: the login is refused
   {
      MockFtpServer srv;
      ftp_tree(srv);
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid, id;
      ftp_url(srv, "dave", "secret99", url);
      open_session(f, url, sid);
      ApiFsOperation done = run_list(f, sid, list_params(0), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
      CHECK(strstr(S(done.error_message), "secret99") == 0);
   }
   // FTP: the server goes away in the middle of the listing
   {
      MockFtpServer srv;
      ftp_tree(srv);
      srv.drop_data = true;
      // lftp waits before it connects again; not for this test
      assert(ResMgr::Set("net:reconnect-interval-base", 0, "0") == 0);
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid, id;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      ApiFsOperation done = run_list(f, sid, list_params(0), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code != LFTP_API_ERR_NOT_FOUND);
      CHECK(done.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
      assert(ResMgr::Set("net:reconnect-interval-base", 0, "15") == 0);
   }
}

// NO_ACCESS (refused or failed, nothing known about the file) is not "not found"
// for the API, and it reads like NO_FILE for everybody else.
static void test_access_error_mapping()
{
   CHECK(api_map_access_error(FileAccess::NO_FILE) == LFTP_API_ERR_NOT_FOUND);
   CHECK(api_map_access_error(FileAccess::NO_ACCESS) == LFTP_API_ERR_REMOTE_PROTOCOL);
   CHECK(api_map_access_error(FileAccess::LOGIN_FAILED) == LFTP_API_ERR_REMOTE_PROTOCOL);
   CHECK(api_map_access_error(FileAccess::FATAL) == LFTP_API_ERR_REMOTE_PROTOCOL);
   CHECK(api_map_access_error(FileAccess::NOT_SUPP) == LFTP_API_ERR_REMOTE_PROTOCOL);
   CHECK(api_map_access_error(FileAccess::SEE_ERRNO) == LFTP_API_ERR_REMOTE_PROTOCOL);
   SMTaskRef<FileAccess> fa(FileAccess::New("ftp", "example.test"));
   CHECK(fa.get() != 0);
   xstring no_file;
   no_file.set(fa->StrError(FileAccess::NO_FILE));
   CHECK(no_file.length() > 0);
   CHECK_EQ(fa->StrError(FileAccess::NO_ACCESS), no_file.get());
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

// how: 0 close the session, 1 destroy the context, 2 cancel, 3 time out.
// stall_login: the server never answers PASS; else it never sends the listing.
static void lifecycle_case(int how, bool stall_login)
{
   // The cases that do not time out measure how long the stalled point takes to
   // be reached; the timeout of case 3 is a multiple of it (cases run in order).
   static long reach_login_ms = 1, reach_data_ms = 1;
   long &reach_ms = stall_login ? reach_login_ms : reach_data_ms;
   MockFtpServer srv;
   ftp_tree(srv);
   srv.stall_pass = stall_login;
   srv.stall_data = !stall_login;
   RemoteFixture *f = new RemoteFixture;
   f->servers.ftp = &srv;
   xstring url, sid, id;
   ftp_url(srv, "alice", "goodpass", url);
   const int pooled = pool_count();
   open_session(*f, url, sid);

   lftp_api_fs_list_params_t p = list_params(0);
   if(how == 3)
      p.limits.timeout_ms = stall_timeout_ms(reach_ms);
   ApiFsOperation op;
   const long t0 = now_ms();
   assert(f->fs.StartList(sid, p, &op).ok());
   id.set(S(op.op_id));
   if(how == 3) {
      // the time is up whether or not the server was reached: assume neither
      op = wait_op(*f, id);
      CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT);
   } else {
      wait_log(*f, srv, stall_login ? "PASS " : "LIST");
      if(now_ms() - t0 > reach_ms)
         reach_ms = now_ms() - t0;
      pump_n(*f, 30);
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING);
   }

   if(how == 0) {
      assert(f->sessions.CloseSession(sid, true).ok());
      f->fs.ReleaseSession(sid, true);
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
   } else if(how == 2) {
      assert(f->fs.CancelOperation(id).ok());
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
   }
   if(how != 1) {
      // a cancelled or timed out operation leaves no connection behind
      CHECK(f->fs.IdleWorkerCount() == 0);
      pump_n(*f, 30);
      CHECK(f->fs.IdleWorkerCount() == 0);
      assert(f->fs.ReleaseOperation(id).ok());
      if(how != 0) {
         assert(f->sessions.CloseSession(sid, true).ok());
         f->fs.ReleaseSession(sid, true);
      }
   }
   delete f;   // how == 1: the context goes with the operation running
   SMTask::CollectGarbage();
   for(int i = 0; i < 30; i++) {
      srv.Step();
      usleep(300);
   }
   CHECK(srv.OpenClients() == 0);
   CHECK(cache_entries() == 0);
   CHECK(pool_count() == pooled);
}

static void test_remote_lifecycle()
{
   for(int how = 0; how < 4; how++) {
      lifecycle_case(how, true);
      lifecycle_case(how, false);
   }
}

// Pumps until the log of the SFTP mock has `needle`.
static void wait_sftp_log(RemoteFixture &f, const char *log_path_arg, const char *needle)
{
   xstring log_path, text;
   log_path.set(log_path_arg);   // an argument from Dirs::sub() is in a buffer that lftp reuses
   for(int i = 0; i < PUMP_LIMIT; i++) {
      read_text(log_path, text);
      if(strstr(text.get(), needle))
         return;
      pump(f);
   }
   fail_wait(needle);
}

// Cancel, timeout, closing the session and destroying the context, while a
// stalled SFTP server holds an operation (how: 0 close, 1 destroy, 2 cancel, 3 time out).
static void sftp_lifecycle_case(int how)
{
   static long reach_ms = 1;
   Dirs d;
   set_sftp_program("stall", d.sub("sftp.log"));
   const int pooled = pool_count();
   RemoteFixture *f = new RemoteFixture;
   xstring sid, id;
   open_mock_verified(*f, "sftp", sid);

   lftp_api_fs_list_params_t p = list_params("sub");
   if(how == 3)
      p.limits.timeout_ms = stall_timeout_ms(reach_ms);
   ApiFsOperation op;
   const long t0 = now_ms();
   assert(f->fs.StartList(sid, p, &op).ok());
   id.set(S(op.op_id));
   if(how == 3) {
      op = wait_op(*f, id);
      CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT);
   } else {
      wait_sftp_log(*f, d.sub("sftp.log"), "OPENDIR");
      if(now_ms() - t0 > reach_ms)
         reach_ms = now_ms() - t0;
      pump_n(*f, 30);
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING);
      if(how == 0) {
         assert(f->sessions.CloseSession(sid, true).ok());
         f->fs.ReleaseSession(sid, true);
         assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      } else if(how == 2) {
         assert(f->fs.CancelOperation(id).ok());
         assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      }
   }
   if(how != 1) {
      CHECK(f->fs.IdleWorkerCount() == 0);
      pump_n(*f, 30);
      CHECK(f->fs.IdleWorkerCount() == 0);
      assert(f->fs.ReleaseOperation(id).ok());
      if(how != 0) {
         assert(f->sessions.CloseSession(sid, true).ok());
         f->fs.ReleaseSession(sid, true);
      }
   }
   delete f;
   SMTask::CollectGarbage();
   CHECK(cache_entries() == 0);
   CHECK(pool_count() == pooled);
}

static void test_sftp_lifecycle()
{
   for(int how = 0; how < 4; how++)
      sftp_lifecycle_case(how);
}

// The same for FISH: a fake `ls` that never answers stalls the listing.
static void fish_lifecycle_case(int how)
{
   static long reach_ms = 1;
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   write_file(d.sub("fish-root/a.txt"), "hello");
   xstring script, marker, ls_body;
   marker.set(d.sub("ls-ran"));
   // the fake `ls` leaves a marker file when the listing reaches it, and never answers
   ls_body.setf("#!/bin/sh\n: > '%s'\nexec sleep 20\n", marker.get());
   make_fish_script_with_ls(d, d.sub("fish-root"), ls_body, script);
   set_fish_program(script);
   const int pooled = pool_count();
   RemoteFixture *f = new RemoteFixture;
   xstring sid, id;
   open_mock_verified(*f, "fish", sid);
   CHECK(access(marker, F_OK) != 0);   // opening the session does not run `ls`

   lftp_api_fs_list_params_t p = list_params(0);
   if(how == 3)
      p.limits.timeout_ms = stall_timeout_ms(reach_ms);
   ApiFsOperation op;
   const long t0 = now_ms();
   assert(f->fs.StartList(sid, p, &op).ok());
   id.set(S(op.op_id));
   if(how == 3) {
      op = wait_op(*f, id);
      CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT);
   } else {
      // the listing is asked for; wait until the fake `ls` has run, then give the session time to settle
      for(int i = 0; i < PUMP_LIMIT && access(marker, F_OK) != 0; i++)
         pump(*f);
      CHECK(access(marker, F_OK) == 0);
      if(now_ms() - t0 > reach_ms)
         reach_ms = now_ms() - t0;
      pump_n(*f, 30);
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING);
      if(how == 0) {
         assert(f->sessions.CloseSession(sid, true).ok());
         f->fs.ReleaseSession(sid, true);
         assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      } else if(how == 2) {
         assert(f->fs.CancelOperation(id).ok());
         assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      }
   }
   if(how != 1) {
      CHECK(f->fs.IdleWorkerCount() == 0);
      pump_n(*f, 30);
      CHECK(f->fs.IdleWorkerCount() == 0);
      assert(f->fs.ReleaseOperation(id).ok());
      if(how != 0) {
         assert(f->sessions.CloseSession(sid, true).ok());
         f->fs.ReleaseSession(sid, true);
      }
   }
   delete f;
   SMTask::CollectGarbage();
   CHECK(cache_entries() == 0);
   CHECK(pool_count() == pooled);
}

static void test_fish_lifecycle()
{
   for(int how = 0; how < 4; how++)
      fish_lifecycle_case(how);
}

// ---------------------------------------------------------------------------
// find, du and glob
// ---------------------------------------------------------------------------

static ApiFsOperation wait_started(RemoteFixture &f, const ApiStatus &st, const ApiFsOperation &started,
                                   lftp_api_fs_op_kind_t kind, xstring &op_id)
{
   if(!st.ok()) {
      (void)fprintf(stderr, "api-fs-remote: Start failed: %d %s\n", static_cast<int>(st.code), S(st.message));
      abort();
   }
   CHECK(started.state == LFTP_API_FS_RUNNING && started.kind == kind);
   op_id.set(S(started.op_id));
   return wait_op(f, op_id);
}

static ApiFsOperation run_find(RemoteFixture &f, const char *sid, const char *path, xstring &op_id, long depth_cap = 0,
                               bool refresh = false, long max_entries = 0)
{
   lftp_api_fs_find_params_t p;
   memset(&p, 0, sizeof(p));
   p.path = path;
   p.refresh = refresh ? 1 : 0;
   p.limits.depth_cap = depth_cap;
   p.limits.max_entries = max_entries;
   ApiFsOperation started;
   ApiStatus st = f.fs.StartFind(sid, p, &started);
   return wait_started(f, st, started, LFTP_API_FS_FIND, op_id);
}

static ApiFsOperation run_du(RemoteFixture &f, const char *sid, const char *path, xstring &op_id)
{
   lftp_api_fs_du_params_t p;
   memset(&p, 0, sizeof(p));
   p.path = path;
   ApiFsOperation started;
   ApiStatus st = f.fs.StartDu(sid, p, &started);
   return wait_started(f, st, started, LFTP_API_FS_DU, op_id);
}

static ApiFsOperation run_glob(RemoteFixture &f, const char *sid, const char *pattern, xstring &op_id)
{
   lftp_api_fs_glob_params_t p;
   memset(&p, 0, sizeof(p));
   p.pattern = pattern;
   ApiFsOperation started;
   ApiStatus st = f.fs.StartGlob(sid, p, &started);
   return wait_started(f, st, started, LFTP_API_FS_GLOB, op_id);
}

static void paths_of(xarray_p<ApiFsEntry> &list, xstring &out)
{
   out.set("");
   for(int i = 0; i < list.count(); i++)
      out.appendf("%s%s", i ? " " : "", S(list[i]->path));
}

static void test_ftp_find_du_glob()
{
   MockFtpServer srv;
   ftp_tree(srv);
   srv.tree.AddFile("/home/alice/dir/other.txt", "abc");
   // empty directories: the FTP parser gets a listing of no bytes
   srv.tree.AddDir("/home/alice/empty");
   srv.tree.AddDir("/home/alice/pub/releases");
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid, id, paths;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);

   // find: the session's directory, every directory read once; a link is an entry
   ApiFsOperation done = run_find(f, sid, "", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK && done.truncated == 0);
   xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
   paths_of(list, paths);
   CHECK_EQ(paths, ". a.txt b.txt dir dir/inner dir/other.txt empty link pub pub/releases");
   CHECK(list[0]->type == LFTP_API_FS_TYPE_DIRECTORY && list[0]->depth == 0);
   CHECK(find_entry(list, "inner")->depth == 2 && find_entry(list, "inner")->size == 2);
   CHECK(find_entry(list, "link")->type == LFTP_API_FS_TYPE_SYMLINK);
   done = run_find(f, sid, "dir", id);
   CHECK(done.state == LFTP_API_FS_DONE);
   paths_of(fetch_entries(f, id), paths);
   CHECK_EQ(paths, "dir dir/inner dir/other.txt");
   done = run_find(f, sid, "nope", id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);

   // du asks for sizes and adds them up
   done = run_du(f, sid, "dir", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   CHECK(done.byte_count == 5 && done.entry_count == 1);
   {
      const ApiFsEntry *e = fetch_entries(f, id)[0];
      CHECK(!strcmp(S(e->path), "dir") && e->size == 5 && e->du_files == 2);
   }

   // glob
   done = run_glob(f, sid, "*.txt", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.truncated == 0);
   paths_of(fetch_entries(f, id), paths);
   CHECK_EQ(paths, "a.txt b.txt");
   done = run_glob(f, sid, "d*/*.txt", id);
   CHECK(done.state == LFTP_API_FS_DONE);
   paths_of(fetch_entries(f, id), paths);
   CHECK_EQ(paths, "dir/other.txt");
   done = run_glob(f, sid, "li*/*", id);   // a link is not entered
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 0);
   done = run_glob(f, sid, "nothing*", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 0);
   done = run_glob(f, sid, "dir/inner", id);
   CHECK(done.state == LFTP_API_FS_DONE);
   paths_of(fetch_entries(f, id), paths);
   CHECK_EQ(paths, "dir/inner");

   // names with a newline never reach the server, whatever the pattern
   ApiFsOperation none;
   lftp_api_fs_glob_params_t gp;
   memset(&gp, 0, sizeof(gp));
   gp.pattern = "a\nDELE x*";
   CHECK(f.fs.StartGlob(sid, gp, &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
   pump_n(f, 20);
   CHECK(!srv.Saw("DELE"));
}

// A directory that contains itself without end stops at the cap; an entry whose
// name climbs out is data and never opened.
static void test_hostile_tree()
{
   MockFtpServer srv;
   ftp_tree(srv);
   srv.tree.AddLoop("/home/alice/loop");
   srv.tree.AddDir("/home/alice/climb");
   srv.tree.AddFile("/home/alice/climb/ok", "x");
   MockNode *up = srv.tree.AddRaw("/home/alice/climb", "../..");
   up->kind = MockNode::DIR_NODE;
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid, id, paths;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);

   ApiFsOperation done = run_find(f, sid, "loop", id, 5);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   CHECK(done.truncated == LFTP_API_FS_TRUNC_DEPTH);
   paths_of(fetch_entries(f, id), paths);
   CHECK_EQ(paths, "loop loop/loop loop/loop/loop loop/loop/loop/loop loop/loop/loop/loop/loop loop/loop/loop/loop/loop/loop");
   // the default cap (64) stops it too
   done = run_find(f, sid, "loop", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.truncated == LFTP_API_FS_TRUNC_DEPTH && done.entry_count == 65);
   // du and glob stop in the same way
   done = run_du(f, sid, "loop", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.truncated == LFTP_API_FS_TRUNC_DEPTH);

   done = run_find(f, sid, "climb", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
   xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
   const ApiFsEntry *e = find_entry(list, "../..");
   CHECK(e == 0 || (!e->operable && !strcmp(S(e->path), "")));
   CHECK(find_entry(list, "ok") != 0);
   pump_n(f, 20);
   CHECK(!srv.Saw(".."));
}


// A directory whose name survives the parser and is no operand ("x\nDELE y" over SFTP) is
// reported as data, never opened, and nothing below it is listed: the walk refuses it by
// itself, not because the parser dropped it.
static void test_hostile_directory_is_not_opened()
{
   Dirs d;
   set_sftp_program("hostile", d.sub("sftp.log"));
   {
      RemoteFixture f;
      xstring sid, id, paths;
      open_mock_verified(f, "sftp", sid);
      for(int kind = 0; kind < 3; kind++) {
         ApiFsOperation done;
         if(kind == 0)
            done = run_find(f, sid, "", id);
         else if(kind == 1)
            done = run_du(f, sid, "", id);
         else
            done = run_glob(f, sid, "*/*", id);
         CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK);
         xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
         CHECK(find_entry(list, "inside") == 0);
         CHECK(!any_entry_contains(list, "DELE y/"));
         if(kind == 0) {
            const ApiFsEntry *e = find_entry(list, "x\nDELE y");
            CHECK(e != 0 && e->type == LFTP_API_FS_TYPE_DIRECTORY && !e->operable && !strcmp(S(e->path), ""));
            CHECK(find_entry(list, "inner.txt") != 0 && find_entry(list, "~root") != 0);
         } else if(kind == 1) {
            const ApiFsEntry *e = find_entry(list, "x\nDELE y");
            CHECK(e != 0 && !e->operable && !strcmp(S(e->path), "") && e->du_files == 0);
         } else {
            paths_of(list, paths);
            CHECK_EQ(paths, "sub/inner.txt");   // the directory matched "*" and was not entered
         }
      }
      pump_n(f, 20);
   }
   xstring text;
   read_text(d.sub("sftp.log"), text);
   CHECK(strstr(text.get(), "OPENDIR") != 0);
   CHECK(!strstr(text.get(), "DELE") && !strstr(text.get(), "inside"));
}

// A base that is not there matches nothing on every kind of server, with and without a wildcard
// after it; any other failure at the start stays a failure.
static void glob_matches_nothing(RemoteFixture &f, const char *sid)
{
   static const char *const patterns[] = { "nope", "nope/*", "nope/*/x*", "nope*/x" };
   for(size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
      xstring id;
      ApiFsOperation done = run_glob(f, sid, patterns[i], id);
      if(done.state != LFTP_API_FS_DONE || done.entry_count != 0)
         (void)fprintf(stderr, "glob '%s': state %d error %d entries %ld\n", patterns[i], static_cast<int>(done.state),
                       static_cast<int>(done.error_code), done.entry_count);
      CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK && done.entry_count == 0);
   }
}

static void test_glob_missing_base_everywhere()
{
   {
      MockFtpServer srv;
      ftp_tree(srv);
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      glob_matches_nothing(f, sid);
   }
   {
      MockHttpServer srv;
      srv.tree.AddFile("/pub/a.txt", "hello");
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid;
      http_url(srv, "", "/pub/", url);
      open_session(f, url, sid);
      glob_matches_nothing(f, sid);
   }
   {
      Dirs d;
      set_sftp_program("plain", d.sub("sftp.log"));
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "sftp", sid);
      glob_matches_nothing(f, sid);
   }
   {
      Dirs d;
      assert(mkdir(d.sub("fish-root"), 0700) == 0);
      write_file(d.sub("fish-root/a.txt"), "hello");
      xstring script;
      make_fish_script(d, d.sub("fish-root"), script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      glob_matches_nothing(f, sid);
   }
   // another failure at the start is the operation's
   {
      Dirs d;
      set_sftp_program("denied", d.sub("sftp.log"));
      RemoteFixture f;
      xstring sid, id;
      open_mock_verified(f, "sftp", sid);
      ApiFsOperation done = run_glob(f, sid, "locked/*", id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
   }
}

// An entry cut and a subdirectory that cannot be read, on a remote tree (SFTP, permission denied).
static void test_remote_walk_limits()
{
   Dirs d;
   set_sftp_program("denied", d.sub("sftp.log"));
   RemoteFixture f;
   xstring sid, id, paths;
   open_mock_verified(f, "sftp", sid);

   // locked refuses its listing: reported as an item error, the rest of the tree is walked
   ApiFsOperation done = run_find(f, sid, "", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.error_code == LFTP_API_OK && done.truncated == 0);
   CHECK(done.items_failed == 1);
   paths_of(fetch_entries(f, id), paths);
   CHECK_EQ(paths, ". a.txt link locked sub sub/inner.txt");
   xarray_p<ApiFsItemError> &errors = error_scratch();
   CHECK(f.fs.GetItemErrors(id, errors).ok());
   CHECK(errors.count() == 1 && !strcmp(S(errors[0]->path), "locked"));
   CHECK(errors[0]->code == LFTP_API_ERR_REMOTE_PROTOCOL && strstr(S(errors[0]->message), "ermission") != 0);

   // the entry limit counts the start and every entry a listing returns
   done = run_find(f, sid, "", id, 0, false, 3);
   CHECK(done.state == LFTP_API_FS_DONE && done.truncated == LFTP_API_FS_TRUNC_ENTRIES && done.entry_count == 3);
   paths_of(fetch_entries(f, id), paths);
   CHECK_EQ(paths, ". a.txt link");
   done = run_find(f, sid, "", id, 0, false, 6);
   CHECK(done.state == LFTP_API_FS_DONE && done.truncated == 0 && done.entry_count == 6);
   // the cut is in a subdirectory: what was read before it is kept
   done = run_find(f, sid, "", id, 0, false, 5);
   CHECK(done.state == LFTP_API_FS_DONE && done.truncated == LFTP_API_FS_TRUNC_ENTRIES && done.entry_count == 5);
   paths_of(fetch_entries(f, id), paths);
   CHECK_EQ(paths, ". a.txt link locked sub");
}

// refresh sends the listings again; without it a second walk comes from the cache.
static void test_remote_walk_refresh()
{
   MockFtpServer srv;
   ftp_tree(srv);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid, id;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
   ApiFsOperation done = run_find(f, sid, "dir", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 2);
   const int first = srv.Count("LIST");
   CHECK(first >= 1);
   done = run_find(f, sid, "dir", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 2);
   CHECK(srv.Count("LIST") == first);
   done = run_find(f, sid, "dir", id, 0, true);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 2);
   CHECK(srv.Count("LIST") == 2 * first);
}

// ---------------------------------------------------------------------------
// cat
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

static ApiFsOperation run_cat(RemoteFixture &f, const char *sid, const lftp_api_fs_cat_params_t &p, xstring &op_id)
{
   ApiFsOperation op;
   ApiStatus st = f.fs.StartCat(sid, p, &op);
   if(!st.ok()) {
      (void)fprintf(stderr, "api-fs-remote: StartCat failed: %d %s\n", static_cast<int>(st.code), S(st.message));
      abort();
   }
   CHECK(op.kind == LFTP_API_FS_CAT && op.state == LFTP_API_FS_RUNNING);
   op_id.set(S(op.op_id));
   return wait_op(f, op_id);
}

static void cat_bytes(RemoteFixture &f, const char *op_id, xstring &out)
{
   assert(f.fs.ReadOperationData(op_id, 0, 0, &out).ok());
}

static bool same_bytes(const xstring &a, const xstring &b)
{
   return a.length() == b.length() && (a.length() == 0 || memcmp(a.get(), b.get(), a.length()) == 0);
}

// The content of the operation is exactly `expected`.
static void check_cat(RemoteFixture &f, const char *sid, const lftp_api_fs_cat_params_t &p, const xstring &expected,
                      int flags = 0)
{
   xstring id, got;
   ApiFsOperation op = run_cat(f, sid, p, id);
   if(op.state != LFTP_API_FS_DONE)
      (void)fprintf(stderr, "api-fs-remote: cat of %s ended %d, error %d \"%s\"\n", p.path, static_cast<int>(op.state),
                    static_cast<int>(op.error_code), S(op.error_message));
   CHECK(op.state == LFTP_API_FS_DONE && op.error_code == LFTP_API_OK);
   CHECK(op.truncated == flags);
   CHECK(op.byte_count == static_cast<long long>(expected.length()));
   cat_bytes(f, id, got);
   CHECK(same_bytes(got, expected));
   assert(f.fs.ReleaseOperation(id).ok());
}

static void check_cat_fails(RemoteFixture &f, const char *sid, const lftp_api_fs_cat_params_t &p, lftp_api_err_t code)
{
   xstring id, got;
   ApiFsOperation op = run_cat(f, sid, p, id);
   if(op.state != LFTP_API_FS_FAILED || op.error_code != code)
      (void)fprintf(stderr, "api-fs-remote: cat of %s ended %d, error %d \"%s\"\n", p.path, static_cast<int>(op.state),
                    static_cast<int>(op.error_code), S(op.error_message));
   CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == code);
   CHECK(op.byte_count == 0);
   cat_bytes(f, id, got);
   CHECK(got.length() == 0);   // a failed cat holds nothing
   assert(f.fs.ReleaseOperation(id).ok());
}

// The cases every protocol must pass: bin (1000 bytes), big (100000) and empty.
static void common_cat_cases(RemoteFixture &f, const char *sid, const char *bin, const char *big, const char *empty,
                             const char *missing)
{
   xstring bytes, big_bytes, none, expect;
   mock_pattern(bytes, 1000);
   mock_pattern(big_bytes, 100000);
   none.set("");
   check_cat(f, sid, cat_params(bin), bytes);
   check_cat(f, sid, cat_params(empty), none);
   check_cat(f, sid, cat_params(big, 0, 200000), big_bytes);   // more than the 64 KiB the buffer holds
   check_cat(f, sid, cat_params(big), big_bytes);
   expect.nset(bytes.get() + 400, static_cast<int>(bytes.length()) - 400);
   check_cat(f, sid, cat_params(bin, 400), expect);
   check_cat(f, sid, cat_params(bin, 1000), none);
   check_cat(f, sid, cat_params(bin, 7000), none);
   expect.nset(big_bytes.get() + 65000, 35000);
   check_cat(f, sid, cat_params(big, 65000), expect);
   // exactly max_bytes is no truncation, one byte more is an error, or a cut with allow_truncate
   check_cat(f, sid, cat_params(bin, 0, 1000), bytes);
   check_cat_fails(f, sid, cat_params(bin, 0, 999), LFTP_API_ERR_PAYLOAD_TOO_LARGE);
   expect.nset(bytes.get(), 999);
   check_cat(f, sid, cat_params(bin, 0, 999, true), expect, LFTP_API_FS_TRUNC_BYTES);
   check_cat_fails(f, sid, cat_params(big, 0, 70000), LFTP_API_ERR_PAYLOAD_TOO_LARGE);
   expect.nset(big_bytes.get(), 70000);
   check_cat(f, sid, cat_params(big, 0, 70000, true), expect, LFTP_API_FS_TRUNC_BYTES);
   check_cat_fails(f, sid, cat_params(missing), LFTP_API_ERR_NOT_FOUND);
   ApiFsOperation none_op;
   CHECK(f.fs.StartCat(sid, cat_params(bin, 0, 16LL * 1024 * 1024 + 1), &none_op).code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
   CHECK(f.fs.StartCat(sid, cat_params(bin, -1), &none_op).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(f.fs.StartCat(sid, cat_params("dir/"), &none_op).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(f.fs.StartCat(sid, cat_params("bm:x"), &none_op).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(f.fs.StartCat(sid, cat_params("a\nDELE b"), &none_op).code == LFTP_API_ERR_INVALID_ARGUMENT);
   xstring list_id;
   run_list(f, sid, list_params(0), list_id);
   xstring got;
   CHECK(f.fs.ReadOperationData(list_id, 0, 0, &got).code == LFTP_API_ERR_INVALID_ARGUMENT);
}

static void ftp_cat_tree(MockFtpServer &srv)
{
   xstring bytes;
   ftp_tree(srv);
   mock_pattern(bytes, 1000);
   srv.tree.AddFile("/home/alice/bin.dat")->content.set(bytes);
   mock_pattern(bytes, 100000);
   srv.tree.AddFile("/home/alice/big.dat")->content.set(bytes);
   srv.tree.AddFile("/home/alice/empty.dat");
   srv.tree.AddFile("/home/alice/dir/~bob", "bob in dir");
   srv.tree.AddFile("/home/alice/~bob", "BOB AT THE TOP");
}

static void test_ftp_cat()
{
   const int pooled = pool_count();
   {
      MockFtpServer srv;
      ftp_cat_tree(srv);
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      common_cat_cases(f, sid, "bin.dat", "big.dat", "empty.dat", "nope.dat");
      CHECK(ftp_command(srv, "REST"));
      CHECK(srv.Saw("REST 400") && srv.Saw("REST 65000"));
      // in a directory, by an absolute path, and by a path with a name that is a home directory
      xstring bytes, want;
      mock_pattern(bytes, 1000);
      check_cat(f, sid, cat_params("/home/alice/bin.dat"), bytes);
      want.set("bob in dir");
      check_cat(f, sid, cat_params("dir/~bob"), want);
      want.set("BOB AT THE TOP");
      check_cat(f, sid, cat_params("./~bob"), want);
      // the name is asked for as "./~bob" below its directory, never as "~bob"
      CHECK(srv.Saw("RETR ./~bob"));
      CHECK(!srv.Saw("RETR ~bob") && !srv.Saw("RETR /~bob") && !srv.Saw("RETR dir/~bob"));
      // no command was injected by a name
      CHECK(!srv.Saw("DELE"));
      // a directory is not a file
      check_cat_fails(f, sid, cat_params("dir"), LFTP_API_ERR_NOT_FOUND);
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   SMTask::CollectGarbage();
   CHECK(cache_entries() == 0);
   CHECK(pool_count() == pooled);
}

// Cancel, timeout, closing the session and destroying the context while a
// transfer is stalled (how: 0 close, 1 destroy, 2 cancel, 3 time out).
static void cat_lifecycle_case(int how)
{
   static long reach_ms = 1;
   MockFtpServer srv;
   ftp_cat_tree(srv);
   srv.stall_data = true;
   RemoteFixture *f = new RemoteFixture;
   f->servers.ftp = &srv;
   xstring url, sid, id;
   ftp_url(srv, "alice", "goodpass", url);
   const int pooled = pool_count();
   open_session(*f, url, sid);

   lftp_api_fs_cat_params_t p = cat_params("big.dat");
   if(how == 3)
      p.timeout_ms = stall_timeout_ms(reach_ms);
   ApiFsOperation op;
   const long t0 = now_ms();
   assert(f->fs.StartCat(sid, p, &op).ok());
   id.set(S(op.op_id));
   if(how == 3) {
      op = wait_op(*f, id);
      CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT);
      xstring got;
      cat_bytes(*f, id, got);
      CHECK(got.length() == 0 && op.byte_count == 0);
   } else {
      wait_log(*f, srv, "RETR");
      if(now_ms() - t0 > reach_ms)
         reach_ms = now_ms() - t0;
      pump_n(*f, 30);
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING && op.byte_count == 0);
      if(how == 0) {
         assert(f->sessions.CloseSession(sid, true).ok());
         f->fs.ReleaseSession(sid, true);
         assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      } else if(how == 2) {
         assert(f->fs.CancelOperation(id).ok());
         assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
      }
   }
   if(how != 1) {
      CHECK(f->fs.IdleWorkerCount() == 0);
      pump_n(*f, 30);
      CHECK(f->fs.IdleWorkerCount() == 0);
      assert(f->fs.ReleaseOperation(id).ok());
      if(how != 0) {
         assert(f->sessions.CloseSession(sid, true).ok());
         f->fs.ReleaseSession(sid, true);
      }
   }
   delete f;
   SMTask::CollectGarbage();
   for(int i = 0; i < 30; i++) {
      srv.Step();
      usleep(300);
   }
   CHECK(srv.OpenClients() == 0);
   CHECK(cache_entries() == 0);
   CHECK(pool_count() == pooled);
}

static void test_cat_lifecycle()
{
   for(int how = 0; how < 4; how++)
      cat_lifecycle_case(how);
}

// A finished cat leaves its connection for the next operation of the session.
static void test_cat_reuses_the_connection()
{
   MockFtpServer srv;
   ftp_cat_tree(srv);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid, bytes, tail;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
   mock_pattern(bytes, 1000);
   check_cat(f, sid, cat_params("bin.dat"), bytes);
   check_cat(f, sid, cat_params("bin.dat"), bytes);
   tail.nset(bytes.get() + 10, static_cast<int>(bytes.length()) - 10);
   check_cat(f, sid, cat_params("bin.dat", 10), tail);
   CHECK(srv.accepted == 1);
}

static void test_http_cat()
{
   const int pooled = pool_count();
   {
      MockHttpServer srv, other;
      xstring bytes, want;
      srv.tree.AddDir("/pub");
      mock_pattern(bytes, 1000);
      srv.tree.AddFile("/pub/bin.dat")->content.set(bytes);
      mock_pattern(bytes, 100000);
      srv.tree.AddFile("/pub/big.dat")->content.set(bytes);
      srv.tree.AddFile("/pub/empty.dat");
      srv.tree.AddFile("/pub/dir/~bob", "bob in dir");
      srv.tree.AddFile("/~bob", "DECOY: THE RESOURCE /~bob");
      srv.tree.AddFile("/pub/dir/moved", "x");
      srv.tree.AddFile("/pub/to_other", "x");
      srv.tree.AddFile("/pub/to_same", "x");
      srv.tree.AddFile("/pub/a.txt", "hello");
      xstring loc;
      loc.setf("http://u:secret@127.0.0.1:%d/x", other.Port());
      srv.AddRedirect("/pub/to_other", 302, loc);
      srv.AddRedirect("/pub/to_same", 302, "/pub/a.txt");
      RemoteFixture f;
      f.servers.http = &srv;
      f.servers.http2 = &other;
      xstring url, sid;
      http_url(srv, "", "/pub/", url);
      open_session(f, url, sid);
      common_cat_cases(f, sid, "bin.dat", "big.dat", "empty.dat", "nope.dat");
      CHECK(srv.Saw("Range: bytes=400-"));
      want.set("bob in dir");
      check_cat(f, sid, cat_params("dir/~bob"), want);
      CHECK(!srv.Saw(" /~bob "));   // the decoy resource was never asked for
      // a redirect is an error: no second request, no other connection, no password in the text
      const int gets = srv.Count("GET /pub/to_same ");
      for(int i = 0; i < 2; i++) {
         xstring id;
         ApiFsOperation op = run_cat(f, sid, cat_params(i ? "to_other" : "to_same"), id);
         CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
         CHECK(!strstr(S(op.error_message), "secret"));
         xstring got;
         cat_bytes(f, id, got);
         CHECK(got.length() == 0);
         assert(f.fs.ReleaseOperation(id).ok());
      }
      CHECK(srv.Count("GET /pub/to_same ") == gets + 1);
      CHECK(!srv.Saw("GET /pub/a.txt "));
      CHECK(other.accepted == 0);
      // a directory without its slash is a redirect too
      check_cat_fails(f, sid, cat_params("dir"), LFTP_API_ERR_REMOTE_PROTOCOL);
      CHECK(other.accepted == 0);
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   SMTask::CollectGarbage();
   CHECK(cache_entries() == 0);
   CHECK(pool_count() == pooled);
}

static void test_sftp_cat()
{
   Dirs d;
   set_sftp_program("data", d.sub("sftp.log"));
   const int pooled = pool_count();
   {
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "sftp", sid);
      common_cat_cases(f, sid, "bin.dat", "big.dat", "empty.dat", "nope.dat");
      xstring want;
      want.set("tilde file");
      check_cat(f, sid, cat_params("sub/~tilde"), want);
      xstring text;
      read_text(d.sub("sftp.log"), text);
      // the name is below its directory and never alone or at the root
      CHECK(strstr(text.get(), "OPEN /home/test/sub/~tilde\n"));
      CHECK(!strstr(text.get(), "OPEN ~tilde") && !strstr(text.get(), "OPEN /~tilde"));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   SMTask::CollectGarbage();
   CHECK(cache_entries() == 0);
   CHECK(pool_count() == pooled);
}

// ---------------------------------------------------------------------------
// Core fixes
// ---------------------------------------------------------------------------

// With http:use-propfind on, the reply to a request for "./~bob" is named "~bob":
// it must be taken for the file that was asked for.
static void test_http_propfind_tilde_name()
{
   MockHttpServer srv;
   srv.EnablePropfind();
   srv.tree.AddFile("/pub/~bob", "12345");
   srv.tree.AddFile("/~bob", "123456789012");   // the decoy
   srv.tree.AddFile("/pub/plain", "abc");
   srv.Hide("/pub/~bob");   // left out of the PROPFIND listing of /pub/: it is asked for by name
   assert(ResMgr::Set("http:use-propfind", 0, "yes") == 0);
   {
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid, id;
      http_url(srv, "", "/pub/", url);
      open_session(f, url, sid);
      for(int exact = 0; exact < 2; exact++) {
         ApiFsOperation done = run_list(f, sid, list_params("./~bob", false, true, exact != 0), id);
         if(done.state != LFTP_API_FS_DONE)
            (void)fprintf(stderr, "api-fs-remote: list ended %d, error %d \"%s\"\n", static_cast<int>(done.state),
                          static_cast<int>(done.error_code), S(done.error_message));
         CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
         const ApiFsEntry *e = fetch_entries(f, id)[0];
         CHECK(!strcmp(S(e->name), "~bob") && e->has_size && e->size == 5);
      }
      CHECK(srv.Saw("PROPFIND"));
      CHECK(!srv.Saw(" /~bob "));   // the decoy was never requested
      // the same with sub/~bob in a directory the session is not in
      srv.tree.AddFile("/pub/sub/~bob", "xyz");
      srv.Hide("/pub/sub/~bob");
      ApiFsOperation done = run_list(f, sid, list_params("sub/~bob", false, true), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      CHECK(fetch_entries(f, id)[0]->size == 3);
      // an ordinary file still works, and a missing one is missing
      done = run_list(f, sid, list_params("plain", false, true), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      done = run_list(f, sid, list_params("./~nobody", false, true), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// The session's directory /pub/~bob/ does not exist; listing "." falls back to
// /pub/ and must ask for "./~bob" (this directory's name), never for "~bob",
// which the server maps to the decoy /~bob.
static void test_http_dot_in_missing_tilde_dir()
{
   MockHttpServer srv;
   srv.tree.AddFile("/~bob", "123456789012");   // the decoy
   srv.tree.AddFile("/pub/plain", "abc");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid, id;
   http_url(srv, "", "/pub/~bob/", url);
   open_session(f, url, sid);
   for(int exact = 0; exact < 2; exact++) {
      ApiFsOperation done = run_list(f, sid, list_params(".", false, true, exact != 0), id);
      CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
   }
   CHECK(!srv.Saw(" /~bob "));   // the decoy was never requested
}

// The request with this request line was sent with the cookie "c=1".
static bool sent_cookie(const MockHttpServer &srv, const char *request_line)
{
   const char *p = strstr(srv.log.get() ? srv.log.get() : "", request_line);
   if(!p)
      return false;
   const char *end = strstr(p, "\r\n\r\n");
   const char *cookie = strstr(p, "\r\nCookie: c=1\r\n");
   return cookie && end && cookie < end;
}

// A cookie for "/~user" is sent from a session whose directory is below it.
static void test_http_home_cookie()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/plain", "abc");
   srv.tree.AddFile("/~user/sub/plain", "abc");
   assert(ResMgr::Set("http:cookie", "127.0.0.1;path=/~user", "c=1") == 0);
   {
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid, id;
      http_url(srv, "", "/pub/", url);
      open_session(f, url, sid);
      ApiSessionInfo info;
      assert(f.sessions.ChangeRemoteDir(sid, "/~user", false, &info).ok());
      ApiFsOperation done = run_list(f, sid, list_params(0), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      CHECK(sent_cookie(srv, "GET /~user/ HTTP"));
      assert(f.sessions.ChangeRemoteDir(sid, "sub", false, &info).ok());
      done = run_list(f, sid, list_params(0), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
      CHECK(sent_cookie(srv, "GET /~user/sub/ HTTP"));
   }
   assert(ResMgr::Set("http:cookie", "127.0.0.1;path=/~user", static_cast<const char *>(0)) == 0);
}

// A PROPFIND reply whose body is not valid ends the request with an error and
// does not crash the client. (The session fails first, so this does not reach
// the buffer branch that the test below sets up.)
static void test_http_propfind_bad_body()
{
   MockHttpServer srv;
   srv.EnablePropfind(true);
   srv.tree.AddFile("/pub/~bob", "12345");
   srv.tree.AddFile("/pub/a.txt", "hello");
   srv.Hide("/pub/~bob");
   assert(ResMgr::Set("http:use-propfind", 0, "yes") == 0);
   {
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid, id;
      http_url(srv, "", "/pub/", url);
      open_session(f, url, sid);
      ApiFsOperation done = run_list(f, sid, list_params("./~bob", false, true, true), id);
      CHECK(done.state == LFTP_API_FS_FAILED);
      done = run_list(f, sid, list_params("a.txt", false, true, true), id);
      CHECK(done.state == LFTP_API_FS_FAILED || done.state == LFTP_API_FS_DONE);
      CHECK(srv.Saw("PROPFIND"));
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// Http::Do on an error in the buffer of a PROPFIND reply: the text and the
// "fatal" flag are read before the buffer is released.
// Access to three members that no code outside the classes reaches: an explicit
// instantiation is the one place where the access rules do not apply. Only the
// test that needs a state the protocol never produces uses them.
template<typename Tag, typename Tag::type Member> struct StealMember {
   friend typename Tag::type steal(Tag) { return Member; }
};
struct HttpPropfindMember { typedef SMTaskRef<IOBuffer> Http::*type; friend type steal(HttpPropfindMember); };
struct AccessModeMember { typedef int FileAccess::*type; friend type steal(AccessModeMember); };
struct AccessInfoSetMember { typedef FileSet *FileAccess::*type; friend type steal(AccessInfoSetMember); };
template struct StealMember<HttpPropfindMember, &Http::propfind>;
template struct StealMember<AccessModeMember, &FileAccess::mode>;
template struct StealMember<AccessInfoSetMember, &FileAccess::fileset_for_info>;

static void test_http_propfind_error_branch()
{
   for(int how = 0; how < 2; how++) {
      SMTaskRef<FileAccess> fa(FileAccess::New("http", "127.0.0.1", 0));
      CHECK(fa.get() != 0);
      Http *h = static_cast<Http *>(fa.get_non_const());
      FileSet info_set;
      FileInfo *fi = new FileInfo("x");
      fi->need = FileInfo::SIZE;
      info_set.Add(fi);
      info_set.rewind();
      fa.get_non_const()->*steal(AccessModeMember()) = how == 0 ? FileAccess::CHANGE_DIR : FileAccess::ARRAY_INFO;
      fa.get_non_const()->*steal(AccessInfoSetMember()) = &info_set;
      IOBuffer *buf = new IOBuffer(IOBuffer::GET);
      buf->SetError("reply body failed", true);
      h->*steal(HttpPropfindMember()) = buf;
      (void)h->Do();
      CHECK((h->*steal(HttpPropfindMember())).get() == 0);
      if(how == 0) {
         // the session fails with the text of the buffer
         CHECK(h->GetErrorCode() == FileAccess::NO_FILE);
         CHECK(strstr(h->StrError(FileAccess::NO_FILE), "reply body failed") != 0);
      } else {
         // a fatal error moves on to the next file of the request
         CHECK(info_set.curr_index() >= 1 || info_set.curr() == 0);
      }
      fa.get_non_const()->*steal(AccessInfoSetMember()) = 0;
      fa->Close();
   }
}

// SFtpDirList takes the file set of the session at the end of a listing; a
// session that was closed under it has none.
static void test_sftp_dirlist_session_closed()
{
   Dirs d;
   set_sftp_program("plain", d.sub("sftp.log"));
   SMTaskRef<FileAccess> session(FileAccess::New("sftp", "mocksftpdirlist", 0));
   assert(session.get() != 0);
   session->Connect("mocksftpdirlist", 0);
   session->Login("test", "pw");
   ArgV *args = new ArgV("ls");
   args->Append("");
   SMTaskRef<DirList> list(session->MakeDirList(args));
   assert(list.get() != 0);
   // run until the listing is requested of the server, then close the session
   int i;
   for(i = 0; i < PUMP_LIMIT && !(session->IsOpen() && session->OpenMode() == FileAccess::LONG_LIST); i++) {
      SMTask::Schedule();
      SMTask::CollectGarbage();
      usleep(300);
   }
   CHECK(i < PUMP_LIMIT);
   session->Close();
   for(i = 0; i < 200 && !list->Done() && !list->Error(); i++) {
      SMTask::Schedule();
      SMTask::CollectGarbage();
      usleep(300);
   }
   CHECK(list->Error());   // closed before the listing came: not an empty directory
   list.unset();
   session.unset();
   SMTask::CollectGarbage();
}

// `api-fs-remote NAME` runs only the test NAME (for work on one test)
// ---------------------------------------------------------------------------
// mkdir, rm, rmdir, mv, ln and chmod
// ---------------------------------------------------------------------------

// One call: the Start result, and when it started, the finished record.
struct MutCall {
   ApiStatus st;
   ApiFsOperation op;
   bool ran;
   MutCall() : ran(false) {}
   lftp_api_err_t code() const { return ran ? op.error_code : st.code; }
   bool done() const { return ran && op.state == LFTP_API_FS_DONE && op.items_failed == 0; }
   bool failed_with(lftp_api_err_t c) const { return code() == c && (!ran || op.state == LFTP_API_FS_FAILED); }
};

static void finish_call(RemoteFixture &f, MutCall &c, const ApiFsOperation &started, lftp_api_fs_op_kind_t kind)
{
   c.ran = c.st.ok();
   if(!c.ran)
      return;
   CHECK(started.state == LFTP_API_FS_RUNNING && started.kind == kind);
   xstring id(S(started.op_id));
   c.op = wait_op(f, id);
   assert(f.fs.ReleaseOperation(id).ok());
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

static MutCall m_mkdir(RemoteFixture &f, const char *sid, const char *path, bool parents = false)
{
   MutCall c;
   const char *paths[1] = { path };
   ApiFsOperation started;
   c.st = f.fs.StartMkdir(sid, paths_params(paths, 1, parents), &started);
   finish_call(f, c, started, LFTP_API_FS_MKDIR);
   return c;
}

static MutCall m_rm(RemoteFixture &f, const char *sid, const char *path)
{
   MutCall c;
   const char *paths[1] = { path };
   lftp_api_fs_rm_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = 1;
   ApiFsOperation started;
   c.st = f.fs.StartRm(sid, p, &started);
   finish_call(f, c, started, LFTP_API_FS_RM);
   return c;
}

static MutCall m_rmdir(RemoteFixture &f, const char *sid, const char *path)
{
   MutCall c;
   const char *paths[1] = { path };
   ApiFsOperation started;
   c.st = f.fs.StartRmdir(sid, paths_params(paths, 1), &started);
   finish_call(f, c, started, LFTP_API_FS_RMDIR);
   return c;
}

static MutCall m_chmod(RemoteFixture &f, const char *sid, const char *path, const char *mode)
{
   MutCall c;
   const char *paths[1] = { path };
   lftp_api_fs_chmod_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = 1;
   p.mode = mode;
   ApiFsOperation started;
   c.st = f.fs.StartChmod(sid, p, &started);
   finish_call(f, c, started, LFTP_API_FS_CHMOD);
   return c;
}

static MutCall m_mv(RemoteFixture &f, const char *sid, const char *from, const char *to, bool overwrite = false)
{
   MutCall c;
   lftp_api_fs_mv_params_t p;
   memset(&p, 0, sizeof(p));
   p.from = from;
   p.to = to;
   p.overwrite = overwrite ? 1 : 0;
   ApiFsOperation started;
   c.st = f.fs.StartMv(sid, p, &started);
   finish_call(f, c, started, LFTP_API_FS_MV);
   return c;
}

static MutCall m_ln(RemoteFixture &f, const char *sid, const char *target, const char *link_path, bool symbolic)
{
   MutCall c;
   lftp_api_fs_ln_params_t p;
   memset(&p, 0, sizeof(p));
   p.target = target;
   p.link_path = link_path;
   p.symbolic = symbolic ? 1 : 0;
   ApiFsOperation started;
   c.st = f.fs.StartLn(sid, p, &started);
   finish_call(f, c, started, LFTP_API_FS_LN);
   return c;
}

static void show_call(const char *what, const MutCall &c)
{
   (void)fprintf(stderr, "%s: ran %d, Start %d \"%s\", state %d, code %d \"%s\", ok %ld failed %ld\n", what,
                 c.ran ? 1 : 0, static_cast<int>(c.st.code), S(c.st.message), static_cast<int>(c.op.state),
                 static_cast<int>(c.op.error_code), S(c.op.error_message), c.op.items_ok, c.op.items_failed);
}

#define CHECK_CALL(what, call, cond) \
   do { \
      const MutCall &call_ = (call); \
      if(!(cond)) \
         show_call(what, call_); \
      CHECK(cond); \
   } while(0)

// True when the FTP server was asked to change anything.
static bool ftp_changed(const MockFtpServer &srv)
{
   return ftp_command(srv, "DELE") || ftp_command(srv, "RMD") || ftp_command(srv, "MKD") || ftp_command(srv, "RNFR")
          || ftp_command(srv, "RNTO") || ftp_command(srv, "SITE");
}

static bool exists_in(const MockFtpServer &srv, const char *path)
{
   return srv.tree.Has(path);
}

static bool has_entry(RemoteFixture &f, const char *sid, const char *dir, const char *name)
{
   xstring id;
   ApiFsOperation done = run_list(f, sid, list_params(dir, false, true), id);
   CHECK(done.state == LFTP_API_FS_DONE);
   return find_entry(fetch_entries(f, id), name) != 0;
}

static void test_ftp_mutations()
{
   MockFtpServer srv;
   ftp_tree(srv);
   srv.tree.AddFile("/home/alice/c.txt", "c", 0644);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);

   // mkdir, with and without parents
   MutCall c = m_mkdir(f, sid, "newdir");
   CHECK_CALL("mkdir", c, c.done());
   CHECK(srv.tree.IsDir("/home/alice/newdir") && srv.Saw("MKD newdir"));
   c = m_mkdir(f, sid, "newdir");
   CHECK_CALL("mkdir twice", c, c.failed_with(LFTP_API_ERR_CONFLICT));
   c = m_mkdir(f, sid, "newdir", true);
   CHECK_CALL("mkdir -p existing", c, c.done());
   c = m_mkdir(f, sid, "a.txt", true);
   CHECK_CALL("mkdir -p over a file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
   c = m_mkdir(f, sid, "p/q/r", true);
   CHECK_CALL("mkdir -p", c, c.done());
   CHECK(srv.tree.IsDir("/home/alice/p") && srv.tree.IsDir("/home/alice/p/q") && srv.tree.IsDir("/home/alice/p/q/r"));

   // rm: a file and a link; a missing name
   c = m_rm(f, sid, "b.txt");
   CHECK_CALL("rm", c, c.done());
   CHECK(!exists_in(srv, "/home/alice/b.txt") && ftp_command(srv, "DELE"));
   c = m_rm(f, sid, "link");
   CHECK_CALL("rm link", c, c.done());
   CHECK(!exists_in(srv, "/home/alice/link") && exists_in(srv, "/home/alice/a.txt"));
   c = m_rm(f, sid, "missing");
   CHECK_CALL("rm missing", c, c.failed_with(LFTP_API_ERR_NOT_FOUND));
   c = m_rm(f, sid, "dir");
   CHECK_CALL("rm dir", c, c.ran && c.op.state == LFTP_API_FS_FAILED);
   CHECK(srv.tree.IsDir("/home/alice/dir") && exists_in(srv, "/home/alice/dir/inner"));

   // rmdir: an empty one goes, one with a file stays
   c = m_rmdir(f, sid, "newdir");
   CHECK_CALL("rmdir", c, c.done());
   CHECK(!exists_in(srv, "/home/alice/newdir"));
   c = m_rmdir(f, sid, "dir");
   CHECK_CALL("rmdir non-empty", c, c.ran && c.op.state == LFTP_API_FS_FAILED);
   CHECK(exists_in(srv, "/home/alice/dir/inner"));

   // mv: a rename, into a directory by a trailing slash, with a space in the name
   c = m_mv(f, sid, "a.txt", "a2.txt");
   CHECK_CALL("mv", c, c.done());
   CHECK(!exists_in(srv, "/home/alice/a.txt") && exists_in(srv, "/home/alice/a2.txt"));
   CHECK(ftp_command(srv, "RNFR") && ftp_command(srv, "RNTO"));
   c = m_mv(f, sid, "a2.txt", "dir/");
   CHECK_CALL("mv into dir", c, c.done());
   CHECK(exists_in(srv, "/home/alice/dir/a2.txt") && !exists_in(srv, "/home/alice/a2.txt"));
   c = m_mv(f, sid, "c.txt", "with space.txt");
   CHECK_CALL("mv with a space", c, c.done());
   CHECK(exists_in(srv, "/home/alice/with space.txt"));
   c = m_mv(f, sid, "missing", "elsewhere");
   CHECK_CALL("mv missing", c, c.failed_with(LFTP_API_ERR_NOT_FOUND));

   // ln: symbolic and hard
   c = m_ln(f, sid, "dir/inner", "sl", true);
   CHECK_CALL("ln -s", c, c.done());
   const MockNode *n = srv.tree.Find("/home/alice/sl");
   CHECK(n && n->kind == MockNode::LINK_NODE && !strcmp(n->content.get(), "dir/inner"));
   c = m_ln(f, sid, "dir/inner", "hl", false);
   CHECK_CALL("ln", c, c.done());
   n = srv.tree.Find("/home/alice/hl");
   CHECK(n && n->kind == MockNode::FILE_NODE);
   c = m_ln(f, sid, "dir/inner", "hl", false);
   CHECK_CALL("ln onto an existing name", c, c.failed_with(LFTP_API_ERR_CONFLICT));

   // chmod: an absolute and a relative mode
   srv.tree.AddFile("/home/alice/m.txt", "m", 0644);
   c = m_chmod(f, sid, "m.txt", "600");
   CHECK_CALL("chmod 600", c, c.done());
   CHECK(srv.tree.Find("/home/alice/m.txt")->mode == 0600);
   c = m_chmod(f, sid, "m.txt", "u+x");
   CHECK_CALL("chmod u+x", c, c.done());
   CHECK(srv.tree.Find("/home/alice/m.txt")->mode == 0700);
   c = m_chmod(f, sid, "m.txt", "go+r");
   CHECK_CALL("chmod go+r", c, c.done());
   CHECK(srv.tree.Find("/home/alice/m.txt")->mode == 0744);
   c = m_chmod(f, sid, "missing", "600");
   CHECK_CALL("chmod missing", c, c.failed_with(LFTP_API_ERR_NOT_FOUND));
   // a server's own rules apply to the special bits of its files: the mode is sent as asked
   c = m_chmod(f, sid, "m.txt", "4755");
   CHECK_CALL("chmod setuid", c, c.done());
   CHECK(srv.tree.Find("/home/alice/m.txt")->mode == 04755);
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// Every operand of every call that could carry a command: a line break makes the
// call fail at once, and no server sees it.
static void test_ftp_no_command_injection()
{
   MockFtpServer srv;
   ftp_tree(srv);
   srv.tree.AddFile("/home/alice/victim", "keep");
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
   static const char *const bad[] = { "x\nDELE victim", "x\r\nDELE victim", "x\rDELE victim", "dir/x\nDELE victim" };
   for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
      const char *b = bad[i];
      CHECK(m_mkdir(f, sid, b).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_mkdir(f, sid, b, true).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_rm(f, sid, b).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_rmdir(f, sid, b).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_chmod(f, sid, b, "600").code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_mv(f, sid, b, "ok").code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_mv(f, sid, "a.txt", b).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_ln(f, sid, b, "ok", true).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_ln(f, sid, "a.txt", b, true).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_ln(f, sid, b, "ok", false).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_ln(f, sid, "a.txt", b, false).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      // a chmod mode with a line break is no mode
      CHECK(m_chmod(f, sid, "a.txt", b).code() == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   pump_n(f, 50);
   CHECK(!srv.Saw("victim") && !ftp_changed(srv));
   CHECK(exists_in(srv, "/home/alice/victim") && exists_in(srv, "/home/alice/a.txt"));
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// A name that begins with "~" is a name below its directory, never a home directory.
static void test_tilde_leaf()
{
   {
      MockFtpServer srv;
      srv.tree.AddFile("/home/alice/dir/~bob", "bob in dir");
      srv.tree.AddFile("/home/alice/~bob", "BOB AT THE TOP");
      srv.tree.AddFile("/home/bob/keep", "x");
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      MutCall c = m_rm(f, sid, "dir/~bob");
      CHECK_CALL("ftp rm dir/~bob", c, c.done());
      CHECK(!exists_in(srv, "/home/alice/dir/~bob") && exists_in(srv, "/home/alice/~bob"));
      CHECK(!srv.Saw("DELE ~bob") && !srv.Saw("DELE /~bob") && !srv.Saw("DELE dir/~bob"));
      CHECK(srv.Saw("DELE ./~bob"));
      c = m_rm(f, sid, "./~bob");
      CHECK_CALL("ftp rm ./~bob", c, c.done());
      CHECK(!exists_in(srv, "/home/alice/~bob") && exists_in(srv, "/home/bob/keep"));
      // a bare "~bob" is a user's home, and so refused; as a new name it is not made
      CHECK(m_rm(f, sid, "~bob").code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_mv(f, sid, "dir", "~bob").code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(!srv.Saw("RNTO ~bob") && !srv.Saw("RNFR ~bob"));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   {
      MockHttpServer srv;
      srv.tree.AddFile("/pub/dir/~bob", "bob in dir");
      srv.tree.AddFile("/~bob", "DECOY: THE RESOURCE /~bob");
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid;
      http_url(srv, "", "/pub/", url);
      open_session(f, url, sid);
      MutCall c = m_rm(f, sid, "dir/~bob");
      CHECK_CALL("http rm dir/~bob", c, c.done());
      CHECK(!srv.tree.Has("/pub/dir/~bob") && srv.tree.Has("/~bob"));
      CHECK(!srv.Saw("DELETE /~bob") && !srv.Saw("DELETE ~bob"));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
}

// The home directory and what is above it cannot be removed, changed or moved, also
// on a session that has not connected and does not know the home yet.
static void test_home_is_protected()
{
   static const char *const targets[] = { "/home/alice", "/home", "/", "/home/alice/", "~" };
   for(int op = 0; op < 4; op++) {
      for(size_t t = 0; t < sizeof(targets) / sizeof(targets[0]); t++) {
         MockFtpServer srv;
         ftp_tree(srv);
         RemoteFixture f;
         f.servers.ftp = &srv;
         xstring url, sid;
         ftp_url(srv, "alice", "goodpass", url);
         open_session(f, url, sid);
         MutCall c = op == 0   ? m_rm(f, sid, targets[t])
                     : op == 1 ? m_rmdir(f, sid, targets[t])
                     : op == 2 ? m_chmod(f, sid, targets[t], "700")
                               : m_mv(f, sid, targets[t], "elsewhere");
         if(!c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT) || ftp_changed(srv))
            (void)fprintf(stderr, "op %d target '%s'\n", op, targets[t]);
         CHECK_CALL("home", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
         CHECK(!ftp_changed(srv));
         // a session that had not connected finds that out by connecting
         if(t == 0 && op == 0)
            CHECK(c.ran);
         CHECK(exists_in(srv, "/home/alice/a.txt") && srv.tree.IsDir("/home/alice"));
         assert(f.sessions.CloseSession(sid, true).ok());
         f.fs.ReleaseSession(sid, true);
      }
   }
   // an unconnected session still works for a name below the home, by an absolute path
   {
      MockFtpServer srv;
      ftp_tree(srv);
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      MutCall c = m_rm(f, sid, "/home/alice/a.txt");
      CHECK_CALL("rm below the home on a new session", c, c.ran && c.done());
      CHECK(!exists_in(srv, "/home/alice/a.txt"));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   // a server that does not tell the home: nothing is changed
   {
      MockFtpServer srv;
      ftp_tree(srv);
      srv.no_pwd = true;
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      MutCall c = m_rm(f, sid, "/home/alice/a.txt");
      CHECK_CALL("rm without PWD", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      // a name below the working directory cannot be the home or above it
      c = m_rm(f, sid, "a.txt");
      CHECK_CALL("rm a relative name without PWD", c, c.done());
      CHECK(!exists_in(srv, "/home/alice/a.txt"));
      c = m_chmod(f, sid, "/home/alice", "700");
      CHECK_CALL("chmod the home without PWD", c, c.code() == LFTP_API_ERR_CONFLICT || c.code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(!ftp_command(srv, "RMD") && !ftp_command(srv, "SITE") && exists_in(srv, "/home/alice/b.txt"));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
}

// On an FTP server a path is compared without regard to case: "/ALICE" can be the
// home "/alice", and "[ALICE]" its form on a VMS server.
static void test_ftp_home_aliases()
{
   static const char *const targets[] = { "/ALICE", "/Alice", "[ALICE]", "/alice.", "dua0:[alice]" };
   for(size_t t = 0; t < sizeof(targets) / sizeof(targets[0]); t++) {
      MockFtpServer srv;
      srv.tree.AddDir("/alice");
      srv.tree.AddFile("/alice/keep", "k");
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "olga", "olgapass", url);
      open_session(f, url, sid);
      for(int op = 0; op < 4; op++) {
         MutCall c = op == 0   ? m_rm(f, sid, targets[t])
                     : op == 1 ? m_rmdir(f, sid, targets[t])
                     : op == 2 ? m_chmod(f, sid, targets[t], "700")
                               : m_mv(f, sid, targets[t], "elsewhere");
         CHECK_CALL(targets[t], c, c.failed_with(LFTP_API_ERR_CONFLICT));
      }
      CHECK(!ftp_changed(srv) && exists_in(srv, "/alice/keep"));
      // the home itself by its right name is refused for what it is
      CHECK(m_rm(f, sid, "/alice").code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(!ftp_changed(srv));
      // a name below it is not an alias
      MutCall c = m_rm(f, sid, "/alice/keep");
      CHECK_CALL("below the home", c, c.done());
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
}

// "Target absent" is the answer of a listing that worked, and of a lookup of the
// name itself: not a refusal, and not a listing that leaves a name out.
static void test_mv_target_absent()
{
   // the parent cannot be listed: the item fails with that error, nothing is sent
   {
      MockFtpServer srv;
      ftp_tree(srv);
      srv.deny_dir_list = true;
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      MutCall c = m_mv(f, sid, "a.txt", "new.txt");
      CHECK_CALL("mv with the parent refused", c, c.ran && c.op.state == LFTP_API_FS_FAILED);
      CHECK(c.code() != LFTP_API_OK && c.code() != LFTP_API_ERR_CONFLICT);
      CHECK(!ftp_command(srv, "RNFR") && !ftp_command(srv, "RNTO"));
      c = m_ln(f, sid, "a.txt", "sl", true);
      CHECK_CALL("ln with the parent refused", c, c.ran && c.op.state == LFTP_API_FS_FAILED);
      CHECK(!ftp_command(srv, "SITE"));
      CHECK(exists_in(srv, "/home/alice/a.txt") && !exists_in(srv, "/home/alice/new.txt"));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   // the parent's listing leaves the target out, the lookup of the name finds it
   {
      MockFtpServer srv;
      ftp_tree(srv);
      srv.tree.AddFile("/home/alice/ghost", "g")->hidden = true;
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      MutCall c = m_mv(f, sid, "a.txt", "ghost");
      CHECK_CALL("mv onto a hidden file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      c = m_ln(f, sid, "a.txt", "ghost", true);
      CHECK_CALL("ln onto a hidden file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      CHECK(!ftp_command(srv, "RNFR") && !ftp_command(srv, "RNTO") && !ftp_command(srv, "SITE"));
      CHECK(exists_in(srv, "/home/alice/a.txt") && !strcmp(srv.tree.Find("/home/alice/ghost")->content.get(), "g"));
      // and with a name that is not there the same call goes through
      c = m_mv(f, sid, "a.txt", "fresh");
      CHECK_CALL("mv to a fresh name", c, c.done());
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
}

static void test_remote_mv_existing_target()
{
   {
      MockFtpServer srv;
      ftp_tree(srv);
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      MutCall c = m_mv(f, sid, "a.txt", "b.txt");
      CHECK_CALL("mv onto an existing file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      c = m_mv(f, sid, "a.txt", "dir");
      CHECK_CALL("mv onto an existing directory", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      c = m_mv(f, sid, "a.txt", "dir", true);
      CHECK_CALL("mv overwrite onto a directory", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      CHECK(!srv.Saw("RNFR"));
      CHECK(exists_in(srv, "/home/alice/a.txt") && exists_in(srv, "/home/alice/b.txt"));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   {
      MockHttpServer srv;
      srv.tree.AddFile("/pub/a.txt", "a");
      srv.tree.AddFile("/pub/b.txt", "b");
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid;
      http_url(srv, "", "/pub/", url);
      open_session(f, url, sid);
      MutCall c = m_mv(f, sid, "a.txt", "b.txt");
      CHECK_CALL("http mv onto an existing file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      CHECK(!srv.Saw("MOVE"));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
}

static void test_ftp_ln_with_spaces()
{
   MockFtpServer srv;
   ftp_tree(srv);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
   for(int sym = 0; sym < 2; sym++) {
      MutCall c = m_ln(f, sid, "my target", "lnk", sym != 0);
      CHECK_CALL("ln, a target with a space", c, c.code() == LFTP_API_ERR_INVALID_ARGUMENT);
      c = m_ln(f, sid, "a.txt", "my link", sym != 0);
      CHECK_CALL("ln, a link with a space", c, c.code() == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   CHECK(!srv.Saw("SITE"));
   // a name without a space still works
   MutCall c = m_ln(f, sid, "a.txt", "lnk", true);
   CHECK_CALL("ln", c, c.done());
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// ---------------------------------------------------------------------------
// SFTP
// ---------------------------------------------------------------------------

static void test_sftp_mutations()
{
   Dirs d;
   set_sftp_program("plain", d.sub("sftp.log"));
   {
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "sftp", sid);
      MutCall c = m_mkdir(f, sid, "newdir");
      CHECK_CALL("sftp mkdir", c, c.done());
      CHECK(has_entry(f, sid, 0, "newdir"));
      c = m_mkdir(f, sid, "newdir");
      CHECK_CALL("sftp mkdir twice", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      c = m_mkdir(f, sid, "p/q/r", true);
      CHECK_CALL("sftp mkdir -p", c, c.done());
      CHECK(has_entry(f, sid, 0, "p") && has_entry(f, sid, "p", "q") && has_entry(f, sid, "p/q", "r"));
      c = m_rm(f, sid, "a.txt");
      CHECK_CALL("sftp rm", c, c.done());
      CHECK(!has_entry(f, sid, 0, "a.txt"));
      c = m_rm(f, sid, "missing");
      CHECK_CALL("sftp rm missing", c, c.failed_with(LFTP_API_ERR_NOT_FOUND));
      c = m_rmdir(f, sid, "newdir");
      CHECK_CALL("sftp rmdir", c, c.done());
      CHECK(!has_entry(f, sid, 0, "newdir"));
      c = m_rmdir(f, sid, "sub");
      CHECK_CALL("sftp rmdir non-empty", c, c.ran && c.op.state == LFTP_API_FS_FAILED);
      CHECK(has_entry(f, sid, "sub", "inner.txt"));
      c = m_mv(f, sid, "sub/inner.txt", "moved.txt");
      CHECK_CALL("sftp mv", c, c.done());
      CHECK(has_entry(f, sid, 0, "moved.txt") && !has_entry(f, sid, "sub", "inner.txt"));
      c = m_mv(f, sid, "moved.txt", "sub/");
      CHECK_CALL("sftp mv into a directory", c, c.done());
      CHECK(has_entry(f, sid, "sub", "moved.txt"));
      c = m_ln(f, sid, "sub/moved.txt", "sl", true);
      CHECK_CALL("sftp ln -s", c, c.done());
      CHECK(has_entry(f, sid, 0, "sl"));
      // version 3 has no hard link
      c = m_ln(f, sid, "sub/moved.txt", "hl", false);
      CHECK_CALL("sftp ln", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
      CHECK(!has_entry(f, sid, 0, "hl"));
      c = m_chmod(f, sid, "sub/moved.txt", "600");
      CHECK_CALL("sftp chmod", c, c.done());
      xstring lid;
      ApiFsOperation done = run_list(f, sid, list_params("sub", false, true, true), lid);
      CHECK(done.state == LFTP_API_FS_DONE);
      const ApiFsEntry *e = find_entry(fetch_entries(f, lid), "moved.txt");
      CHECK(e != 0 && e->has_mode && (e->mode & 0777) == 0600);
      c = m_chmod(f, sid, "sub/moved.txt", "u+x");
      CHECK_CALL("sftp chmod u+x", c, c.done());
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   xstring text;
   read_text(d.sub("sftp.log"), text);
   CHECK(strstr(text.get(), "MKDIR /home/test/newdir\n") && strstr(text.get(), "REMOVE /home/test/a.txt\n"));
   CHECK(strstr(text.get(), "RMDIR /home/test/newdir\n") && strstr(text.get(), "SYMLINK "));
   CHECK(strstr(text.get(), "SETSTAT /home/test/sub/moved.txt\n"));
   CHECK(!strstr(text.get(), "UNSUPPORTED"));
}

// An overwrite on SFTP version 3 is an error: the server has no way to replace, and
// lftp does not remove the target first (it would be gone if the rename then failed).
static void test_sftp_overwrite()
{
   Dirs d;
   set_sftp_program("plain", d.sub("sftp.log"));
   {
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "sftp", sid);
      MutCall c = m_mv(f, sid, "a.txt", "sub/inner.txt", true);
      CHECK_CALL("sftp mv overwrite", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
      CHECK(has_entry(f, sid, 0, "a.txt") && has_entry(f, sid, "sub", "inner.txt"));
      c = m_mv(f, sid, "a.txt", "sub/inner.txt");
      CHECK_CALL("sftp mv onto an existing file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   xstring text;
   read_text(d.sub("sftp.log"), text);
   CHECK(!strstr(text.get(), "REMOVE /home/test/sub/inner.txt"));
}

// ---------------------------------------------------------------------------
// FISH
// ---------------------------------------------------------------------------

static bool file_exists(const char *path)
{
   struct stat st;
   return lstat(path, &st) == 0;
}

static void test_fish_mutations()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   write_file(d.sub("fish-root/a.txt"), "a");
   write_file(d.sub("fish-root/b.txt"), "b");
   write_file(d.sub("fish-root/c.txt"), "c");
   assert(mkdir(d.sub("fish-root/dir"), 0700) == 0);
   write_file(d.sub("fish-root/dir/inner"), "i");
   assert(chmod(d.sub("fish-root/b.txt"), 0644) == 0);
   xstring script;
   make_fish_script(d, d.sub("fish-root"), script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "fish", sid);
   struct stat st;

   MutCall c = m_mkdir(f, sid, "newdir");
   CHECK_CALL("fish mkdir", c, c.done());
   CHECK(stat(d.sub("fish-root/newdir"), &st) == 0 && S_ISDIR(st.st_mode));
   c = m_mkdir(f, sid, "newdir");
   CHECK_CALL("fish mkdir twice", c, c.failed_with(LFTP_API_ERR_CONFLICT));
   c = m_mkdir(f, sid, "newdir", true);
   CHECK_CALL("fish mkdir -p existing", c, c.done());
   c = m_mkdir(f, sid, "p/q/r", true);
   CHECK_CALL("fish mkdir -p", c, c.done());
   CHECK(stat(d.sub("fish-root/p/q/r"), &st) == 0 && S_ISDIR(st.st_mode));
   c = m_mkdir(f, sid, "a.txt", true);
   CHECK_CALL("fish mkdir -p over a file", c, c.failed_with(LFTP_API_ERR_CONFLICT));

   c = m_rm(f, sid, "a.txt");
   CHECK_CALL("fish rm", c, c.done());
   CHECK(!file_exists(d.sub("fish-root/a.txt")));
   c = m_rm(f, sid, "missing");
   CHECK_CALL("fish rm missing", c, c.failed_with(LFTP_API_ERR_NOT_FOUND));
   c = m_rm(f, sid, "dir");
   CHECK_CALL("fish rm dir", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
   CHECK(file_exists(d.sub("fish-root/dir/inner")));

   c = m_rmdir(f, sid, "newdir");
   CHECK_CALL("fish rmdir", c, c.done());
   CHECK(!file_exists(d.sub("fish-root/newdir")));
   c = m_rmdir(f, sid, "dir");
   CHECK_CALL("fish rmdir non-empty", c, c.ran && c.op.state == LFTP_API_FS_FAILED);
   CHECK(file_exists(d.sub("fish-root/dir/inner")));

   c = m_mv(f, sid, "b.txt", "b2.txt");
   CHECK_CALL("fish mv", c, c.done());
   CHECK(!file_exists(d.sub("fish-root/b.txt")) && file_exists(d.sub("fish-root/b2.txt")));
   c = m_mv(f, sid, "b2.txt", "c.txt");
   CHECK_CALL("fish mv onto an existing file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
   CHECK(file_exists(d.sub("fish-root/b2.txt")));
   c = m_mv(f, sid, "b2.txt", "dir/");
   CHECK_CALL("fish mv into a directory", c, c.done());
   CHECK(file_exists(d.sub("fish-root/dir/b2.txt")));
   c = m_mv(f, sid, "c.txt", "c2.txt");
   CHECK_CALL("fish mv again", c, c.done());

   c = m_ln(f, sid, "dir/inner", "sl", true);
   CHECK_CALL("fish ln -s", c, c.done());
   char buf[64];
   ssize_t n = readlink(d.sub("fish-root/sl"), buf, sizeof(buf) - 1);
   CHECK(n == 9 && !strncmp(buf, "dir/inner", 9));
   c = m_ln(f, sid, "dir/inner", "hl", false);
   CHECK_CALL("fish ln", c, c.done());
   CHECK(stat(d.sub("fish-root/hl"), &st) == 0 && st.st_nlink == 2);
   c = m_ln(f, sid, "dir/inner", "hl", false);
   CHECK_CALL("fish ln onto an existing name", c, c.failed_with(LFTP_API_ERR_CONFLICT));

   c = m_chmod(f, sid, "c2.txt", "600");
   CHECK_CALL("fish chmod", c, c.done());
   CHECK(stat(d.sub("fish-root/c2.txt"), &st) == 0 && (st.st_mode & 07777) == 0600);
   c = m_chmod(f, sid, "c2.txt", "go+r");
   CHECK_CALL("fish chmod go+r", c, c.done());
   CHECK(stat(d.sub("fish-root/c2.txt"), &st) == 0 && (st.st_mode & 07777) == 0644);
   c = m_chmod(f, sid, "missing", "600");
   CHECK_CALL("fish chmod missing", c, c.ran && c.op.state == LFTP_API_FS_FAILED);
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// Names that are shell syntax act on the file with that name, and nothing else.
static void test_fish_no_command_injection()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   write_file(d.sub("fish-root/victim"), "keep");
   static const char *const names[] = { "; touch pwned", "$(touch pwned)", "-rf", "`touch pwned`", "a b", "'q'" };
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
      xstring p;
      p.setf("%s/fish-root/%s", d.root.get(), names[i]);
      write_file(p, "x");
      if(i == 0) {   // `ls` prints the year, not the time, for a date in the future
         const time_t later = time(0) + 86400;
         const struct timespec ts[2] = { { later, 0 }, { later, 0 } };
         assert(utimensat(AT_FDCWD, p, ts, 0) == 0);
      }
   }
   xstring script;
   // The listing is read for the type of a name. An `ls` (uutils) indents every name but the ones
   // that have a quote when one of them has: take the indent away, after a time and after a year.
   make_fish_script_with_ls(d, d.sub("fish-root"),
      "#!/bin/sh\n/bin/ls \"$@\" | sed -e 's/\\([0-9][0-9]:[0-9][0-9]\\)  /\\1 /'"
      " -e 's/\\([A-Z][a-z][a-z] [ 0-9][0-9]  [0-9][0-9][0-9][0-9]\\)  /\\1 /'\n", script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "fish", sid);
   // line breaks are refused before anything is sent
   static const char *const bad[] = { "x\ntouch pwned", "x\r\ntouch pwned", "x\rtouch pwned" };
   for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
      const char *b = bad[i];
      CHECK(m_mkdir(f, sid, b).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_rm(f, sid, b).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_rmdir(f, sid, b).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_chmod(f, sid, b, "600").code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_mv(f, sid, b, "ok").code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_mv(f, sid, "victim", b).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_ln(f, sid, b, "ok", true).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_ln(f, sid, "victim", b, true).code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(m_ln(f, sid, "victim", b, false).code() == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   pump_n(f, 50);
   CHECK(!file_exists(d.sub("fish-root/pwned")) && file_exists(d.sub("fish-root/victim")));
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
      xstring moved, linked;
      moved.setf("moved%d", static_cast<int>(i));
      linked.setf("link%d", static_cast<int>(i));
      MutCall c = m_chmod(f, sid, names[i], "600");
      CHECK_CALL(names[i], c, c.done());
      c = m_ln(f, sid, names[i], linked, true);
      CHECK_CALL(names[i], c, c.done());
      c = m_mv(f, sid, names[i], moved);
      CHECK_CALL(names[i], c, c.done());
      xstring p;
      p.setf("%s/fish-root/%s", d.root.get(), names[i]);
      CHECK(!file_exists(p));
      p.setf("%s/fish-root/%s", d.root.get(), moved.get());
      CHECK(file_exists(p));
      c = m_rm(f, sid, moved);
      CHECK_CALL(names[i], c, c.done());
      CHECK(!file_exists(p));
      CHECK(!file_exists(d.sub("fish-root/pwned")));
      CHECK(file_exists(d.sub("fish-root/victim")));
   }
   // the same names, deleted by their own name
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
      xstring p;
      p.setf("%s/fish-root/%s", d.root.get(), names[i]);
      write_file(p, "x");
      MutCall c = m_rm(f, sid, names[i]);
      CHECK_CALL(names[i], c, c.done());
      CHECK(!file_exists(p) && !file_exists(d.sub("fish-root/pwned")) && file_exists(d.sub("fish-root/victim")));
   }
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// ---------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------

static void test_http_mutations()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a.txt", "hello");
   srv.tree.AddFile("/pub/b.txt", "world");
   srv.tree.AddDir("/pub/sub");
   srv.tree.AddFile("/pub/sub/inner", "xy");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);

   MutCall c = m_mkdir(f, sid, "newdir");
   CHECK_CALL("http mkdir", c, c.done());
   CHECK(srv.tree.IsDir("/pub/newdir") && srv.Saw("MKCOL /pub/newdir"));
   c = m_mkdir(f, sid, "newdir");
   CHECK_CALL("http mkdir twice", c, c.failed_with(LFTP_API_ERR_CONFLICT));
   c = m_mkdir(f, sid, "newdir", true);
   CHECK_CALL("http mkdir -p existing", c, c.done());
   c = m_mkdir(f, sid, "x/y/z", true);
   CHECK_CALL("http mkdir -p", c, c.done());
   CHECK(srv.tree.IsDir("/pub/x") && srv.tree.IsDir("/pub/x/y") && srv.tree.IsDir("/pub/x/y/z"));
   c = m_mkdir(f, sid, "a.txt", true);
   CHECK_CALL("http mkdir -p over a file", c, c.failed_with(LFTP_API_ERR_CONFLICT));

   c = m_rm(f, sid, "a.txt");
   CHECK_CALL("http rm", c, c.done());
   CHECK(!srv.tree.Has("/pub/a.txt") && srv.Saw("DELETE /pub/a.txt"));
   c = m_rm(f, sid, "missing");
   CHECK_CALL("http rm missing", c, c.failed_with(LFTP_API_ERR_NOT_FOUND));
   c = m_rm(f, sid, "sub");
   CHECK_CALL("http rm dir", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
   CHECK(srv.tree.Has("/pub/sub/inner"));

   c = m_mv(f, sid, "sub/inner", "moved");
   CHECK_CALL("http mv", c, c.done());
   CHECK(srv.tree.Has("/pub/moved") && !srv.tree.Has("/pub/sub/inner") && srv.Saw("MOVE /pub/sub/inner"));
   c = m_mv(f, sid, "moved", "b.txt");
   CHECK_CALL("http mv onto an existing file", c, c.failed_with(LFTP_API_ERR_CONFLICT));

   // what HTTP has no verb for
   c = m_ln(f, sid, "b.txt", "sl", true);
   CHECK_CALL("http ln -s", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   c = m_ln(f, sid, "b.txt", "hl", false);
   CHECK_CALL("http ln", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   c = m_chmod(f, sid, "b.txt", "600");
   CHECK_CALL("http chmod", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   c = m_rmdir(f, sid, "newdir");
   CHECK_CALL("http rmdir", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(srv.tree.IsDir("/pub/newdir") && !srv.tree.Has("/pub/sl") && !srv.tree.Has("/pub/hl"));
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// DELETE of a collection removes everything below it: rm takes only what is known to
// be a plain file, and rmdir does not exist.
static void test_http_delete_is_not_recursive()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a.txt", "hello");
   srv.tree.AddFile("/pub/full/f1", "1");
   srv.tree.AddFile("/pub/full/f2", "2");
   srv.tree.AddFile("/pub/idx/hidden1", "h");
   srv.tree.Find("/pub/idx/hidden1")->hidden = true;
   srv.tree.AddDir("/pub/empty");
   srv.AddRedirect("/pub/lnk", 302, "/pub/a.txt");
   srv.AddRedirect("/pub/lnk2", 301, "/pub/full/");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   static const char *const dirs[] = { "full", "idx", "empty", "full/", "idx/" };
   for(size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
      MutCall c = m_rmdir(f, sid, dirs[i]);
      CHECK_CALL(dirs[i], c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
      c = m_rm(f, sid, dirs[i]);
      CHECK_CALL(dirs[i], c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
   }
   MutCall c = m_rm(f, sid, "lnk");
   CHECK_CALL("rm a link that redirects", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
   c = m_rm(f, sid, "lnk2");
   CHECK_CALL("rm a link that redirects to a directory", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
   CHECK(!srv.Saw("DELETE"));
   CHECK(srv.tree.Has("/pub/full/f1") && srv.tree.Has("/pub/full/f2") && srv.tree.Has("/pub/idx/hidden1")
         && srv.tree.IsDir("/pub/empty") && srv.tree.Has("/pub/a.txt"));
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// An index link without a "/" is only a hint: a collection can be listed that way, and a
// redirect looks like a file. rm and an overwriting mv ask the server about the name itself.
static void test_http_index_is_a_hint()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a.txt", "a");
   srv.tree.AddFile("/pub/b.txt", "b");
   srv.tree.AddFile("/pub/c.txt", "c");
   srv.tree.AddDir("/pub/docs");
   srv.tree.AddFile("/pub/docs/keep", "k");
   srv.ListWithoutSlash("/pub/docs");   // answers /pub/docs with 301 to /pub/docs/
   srv.tree.AddFile("/pub/lnk", "listed as a file");
   srv.AddRedirect("/pub/lnk", 301, "/pub/lnk/");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   static const char *const names[] = { "docs", "lnk" };
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
      MutCall c = m_rm(f, sid, names[i]);
      CHECK_CALL(names[i], c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
      c = m_mv(f, sid, "a.txt", names[i], true);
      CHECK_CALL(names[i], c, c.failed_with(LFTP_API_ERR_CONFLICT));
   }
   CHECK(!srv.Saw("DELETE") && !srv.Saw("MOVE"));
   CHECK(srv.tree.Has("/pub/docs/keep") && srv.tree.Has("/pub/lnk") && srv.tree.Has("/pub/a.txt"));
   // a plain file still works, for both
   MutCall c = m_mv(f, sid, "a.txt", "c.txt", true);
   CHECK_CALL("mv overwrite onto a plain file", c, c.done());
   CHECK(srv.Saw("MOVE /pub/a.txt") && !srv.tree.Has("/pub/a.txt") && srv.tree.Has("/pub/c.txt"));
   const MockNode *moved = srv.tree.Find("/pub/c.txt");
   CHECK(moved != 0 && !strcmp(moved->content.get(), "a"));
   c = m_rm(f, sid, "b.txt");
   CHECK_CALL("rm a plain file", c, c.done());
   CHECK(srv.Saw("DELETE /pub/b.txt") && !srv.tree.Has("/pub/b.txt"));
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// chmod follows a symlink on the server: a remote chmod lists the item first and acts only on a
// file or a directory, with an absolute and with a relative mode.
static void test_remote_chmod_refuses_symlinks()
{
   static const char *const modes[] = { "600", "g+w" };
   {
      MockFtpServer srv;
      ftp_tree(srv);   // link -> a.txt (0640)
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      for(size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
         MutCall c = m_chmod(f, sid, "link", modes[i]);
         CHECK_CALL(modes[i], c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
      }
      const MockNode *a = srv.tree.Find("/home/alice/a.txt");
      CHECK(a != 0 && (a->mode & 07777) == 0640 && !ftp_command(srv, "SITE"));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   {
      Dirs d;
      set_sftp_program("plain", d.sub("sftp.log"));
      {
         RemoteFixture f;
         xstring sid;
         open_mock_verified(f, "sftp", sid);
         for(size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
            MutCall c = m_chmod(f, sid, "link", modes[i]);
            CHECK_CALL(modes[i], c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
         }
         MutCall c = m_chmod(f, sid, "a.txt", "600");   // a file still works
         CHECK_CALL("sftp chmod a file", c, c.done());
         assert(f.sessions.CloseSession(sid, true).ok());
         f.fs.ReleaseSession(sid, true);
      }
      xstring text;
      read_text(d.sub("sftp.log"), text);
      CHECK(!strstr(text.get(), "SETSTAT /home/test/link"));
      CHECK(strstr(text.get(), "SETSTAT /home/test/a.txt\n") != 0);
      const char *first = strstr(text.get(), "SETSTAT ");
      CHECK(first != 0 && strstr(first + 1, "SETSTAT ") == 0);   // the one for the file
   }
   {
      Dirs d;
      assert(mkdir(d.sub("fish-root"), 0700) == 0);
      write_file(d.sub("fish-root/secret"), "s");
      assert(chmod(d.sub("fish-root/secret"), 0600) == 0);
      assert(symlink("secret", d.sub("fish-root/sl")) == 0);
      assert(symlink("missing", d.sub("fish-root/dangling")) == 0);
      xstring script;
      make_fish_script(d, d.sub("fish-root"), script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      struct stat st;
      for(size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
         MutCall c = m_chmod(f, sid, "sl", modes[i]);
         CHECK_CALL(modes[i], c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
         c = m_chmod(f, sid, "dangling", modes[i]);
         CHECK_CALL(modes[i], c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
      }
      CHECK(stat(d.sub("fish-root/secret"), &st) == 0 && (st.st_mode & 07777) == 0600);
      MutCall c = m_chmod(f, sid, "secret", "go+r");   // the file itself still works
      CHECK_CALL("fish chmod the file", c, c.done());
      CHECK(stat(d.sub("fish-root/secret"), &st) == 0 && (st.st_mode & 07777) == 0644);
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
}

// The text of a symbolic link is data: a text that starts with the working directory is stored
// as given, not made relative to it.
static void test_remote_ln_keeps_link_text()
{
   {
      MockFtpServer srv;
      ftp_tree(srv);
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      MutCall c = m_ln(f, sid, "/home/alice/a.txt", "dir/abs", true);   // the cwd is /home/alice
      CHECK_CALL("ftp ln -s with an absolute text", c, c.done());
      const MockNode *n = srv.tree.Find("/home/alice/dir/abs");
      CHECK(n != 0 && n->kind == MockNode::LINK_NODE && !strcmp(n->content.get(), "/home/alice/a.txt"));
      c = m_ln(f, sid, "/home/alice/dir/", "abs2", true);
      CHECK_CALL("ftp ln -s onto a directory text", c, c.done());
      n = srv.tree.Find("/home/alice/abs2");
      CHECK(n != 0 && n->kind == MockNode::LINK_NODE && !strcmp(n->content.get(), "/home/alice/dir/"));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   {
      Dirs d;
      set_sftp_program("plain", d.sub("sftp.log"));
      {
         RemoteFixture f;
         xstring sid;
         open_mock_verified(f, "sftp", sid);
         MutCall c = m_ln(f, sid, "/home/test/a.txt", "dir-abs", true);   // the cwd is /home/test
         CHECK_CALL("sftp ln -s with an absolute text", c, c.done());
         assert(f.sessions.CloseSession(sid, true).ok());
         f.fs.ReleaseSession(sid, true);
      }
      xstring text;
      read_text(d.sub("sftp.log"), text);
      CHECK(strstr(text.get(), " -> /home/test/a.txt\n") != 0);
   }
   {
      Dirs d;
      assert(mkdir(d.sub("fish-root"), 0700) == 0);
      write_file(d.sub("fish-root/a.txt"), "a");
      xstring script;
      make_fish_script(d, d.sub("fish-root"), script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      xstring target;
      target.setf("%s/a.txt", d.sub("fish-root"));   // starts with the cwd
      MutCall c = m_ln(f, sid, target, "abs", true);
      CHECK_CALL("fish ln -s with an absolute text", c, c.done());
      char buf[512];
      ssize_t n = readlink(d.sub("fish-root/abs"), buf, sizeof(buf) - 1);
      CHECK(n == static_cast<ssize_t>(target.length()) && !strncmp(buf, target, static_cast<size_t>(n)));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
}

// What a change acts on is typed only from the listing of the directory that holds it. A name that
// listing leaves out may be a symlink that a lookup (CWD, `ls -lLd`, STAT) describes as its target.
static void hidden_link_ftp_case()
{
   MockFtpServer srv;
   ftp_tree(srv);
   srv.tree.AddLink("/home/alice/hl", "a.txt");
   srv.tree.Find("/home/alice/hl")->hidden = true;
   srv.tree.AddLink("/home/alice/hd", "dir");   // CWD enters it: a lookup says "directory"
   srv.tree.Find("/home/alice/hd")->hidden = true;
   srv.tree.AddFile("/home/alice/hf", "hidden file");   // MDTM and SIZE find it: a lookup says "file"
   srv.tree.Find("/home/alice/hf")->hidden = true;
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
   MutCall c = m_chmod(f, sid, "hd", "666");
   CHECK_CALL("ftp chmod of a hidden link to a directory", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   c = m_chmod(f, sid, "hd", "g+w");
   CHECK_CALL("ftp relative chmod of a hidden link", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   c = m_chmod(f, sid, "hf", "666");
   CHECK_CALL("ftp chmod of a hidden file", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   c = m_chmod(f, sid, "hl", "666");
   CHECK_CALL("ftp chmod of a hidden link to a file", c, !c.done());
   c = m_chmod(f, sid, "nothing", "666");
   CHECK_CALL("ftp chmod of a missing name", c, c.failed_with(LFTP_API_ERR_NOT_FOUND));
   const MockNode *a = srv.tree.Find("/home/alice/a.txt");
   CHECK(a != 0 && (a->mode & 07777) == 0640 && !ftp_command(srv, "SITE"));
   // a hidden link is no plain file that mv may replace
   c = m_mv(f, sid, "b.txt", "hf", true);
   CHECK_CALL("ftp mv overwrite onto a hidden file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
   c = m_mv(f, sid, "b.txt", "hl", true);
   CHECK_CALL("ftp mv overwrite onto a hidden link", c, c.failed_with(LFTP_API_ERR_CONFLICT));
   CHECK(!srv.Saw("RNFR") && exists_in(srv, "/home/alice/b.txt"));
   const MockNode *hl = srv.tree.Find("/home/alice/hl");
   CHECK(hl != 0 && hl->kind == MockNode::LINK_NODE);
   // what is listed still works
   c = m_chmod(f, sid, "b.txt", "600");
   CHECK_CALL("ftp chmod of a listed file", c, c.done());
   c = m_mv(f, sid, "b.txt", "a.txt", true);   // the mock's RNTO refuses an existing target: it is sent
   CHECK_CALL("ftp mv overwrite onto a listed file", c, !c.failed_with(LFTP_API_ERR_CONFLICT));
   CHECK(srv.Saw("RNFR"));
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

static void hidden_link_sftp_case()
{
   Dirs d;
   set_sftp_program("hidden", d.sub("sftp.log"));
   {
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "sftp", sid);
      MutCall c = m_chmod(f, sid, "hl", "666");
      CHECK_CALL("sftp chmod of a hidden link", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
      c = m_chmod(f, sid, "hl", "g+w");
      CHECK_CALL("sftp relative chmod of a hidden link", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
      c = m_chmod(f, sid, "nothing", "666");
      CHECK_CALL("sftp chmod of a missing name", c, c.failed_with(LFTP_API_ERR_NOT_FOUND));
      c = m_chmod(f, sid, "a.txt", "600");
      CHECK_CALL("sftp chmod of a listed file", c, c.done());
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   xstring text;
   read_text(d.sub("sftp.log"), text);
   CHECK(strstr(text.get(), "SETSTAT /home/test/a.txt\n") != 0 && !strstr(text.get(), "SETSTAT /home/test/hl"));
   const char *first = strstr(text.get(), "SETSTAT ");
   CHECK(first != 0 && strstr(first + 1, "SETSTAT ") == 0);   // only the one for the file
}

static void hidden_link_fish_case()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   assert(mkdir(d.sub("fish-root/hid"), 0700) == 0);
   write_file(d.sub("fish-root/hid/secret"), "s");
   assert(chmod(d.sub("fish-root/hid/secret"), 0600) == 0);
   write_file(d.sub("fish-root/hid/plain"), "p");
   write_file(d.sub("fish-root/hid/other"), "o");
   assert(symlink("secret", d.sub("fish-root/hid/sl")) == 0);
   // a directory listing leaves `sl` out, while `ls -lLd hid/sl` still describes what it points at
   xstring script;
   make_fish_script_with_ls(d, d.sub("fish-root"),
      "#!/bin/sh\ncase \"$*\" in *-lLd*) exec /bin/ls \"$@\";; esac\n"
      "/bin/ls \"$@\" | sed -e '/ sl -> /d' -e '/^sl$/d'\n", script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "fish", sid);
   struct stat st;
   MutCall c = m_chmod(f, sid, "hid/sl", "666");
   CHECK_CALL("fish chmod of a hidden link", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   c = m_chmod(f, sid, "hid/sl", "g+w");
   CHECK_CALL("fish relative chmod of a hidden link", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(stat(d.sub("fish-root/hid/secret"), &st) == 0 && (st.st_mode & 07777) == 0600);
   c = m_chmod(f, sid, "hid/nothing", "666");
   CHECK_CALL("fish chmod of a missing name", c, c.failed_with(LFTP_API_ERR_NOT_FOUND));
   c = m_mv(f, sid, "hid/plain", "hid/sl", true);
   CHECK_CALL("fish mv overwrite onto a hidden link", c, c.failed_with(LFTP_API_ERR_CONFLICT));
   struct stat lst;
   CHECK(lstat(d.sub("fish-root/hid/sl"), &lst) == 0 && S_ISLNK(lst.st_mode));
   CHECK(stat(d.sub("fish-root/hid/plain"), &st) == 0);
   c = m_chmod(f, sid, "hid/plain", "600");
   CHECK_CALL("fish chmod of a listed file", c, c.done());
   CHECK(stat(d.sub("fish-root/hid/plain"), &st) == 0 && (st.st_mode & 07777) == 0600);
   c = m_mv(f, sid, "hid/plain", "hid/other", true);
   CHECK_CALL("fish mv overwrite onto a listed file", c, c.done());
   CHECK(stat(d.sub("fish-root/hid/plain"), &st) != 0);
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// A parent listing that the server refuses is empty, but successful: it proves nothing.
static void test_fish_refused_parent_listing()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   assert(mkdir(d.sub("fish-root/dir"), 0700) == 0);
   assert(symlink("missing", d.sub("fish-root/dir/d")) == 0);
   assert(mkdir(d.sub("fish-root/open"), 0700) == 0);
   write_file(d.sub("fish-root/a"), "a");
   write_file(d.sub("fish-root/b"), "b");
   write_file(d.sub("fish-root/dir/f"), "f");
   assert(chmod(d.sub("fish-root/dir/f"), 0644) == 0);
   xstring script;
   make_fish_script_with_ls(d, d.sub("fish-root"),
      "#!/bin/sh\ncase \"$PWD:$*\" in */dir:-la*|*-la*/dir) echo \"ls: cannot open directory 'dir': Permission denied\" >&2; exit 2;; esac\n"
      "exec /bin/ls \"$@\"\n", script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "fish", sid);
   struct stat st;
   MutCall c = m_mv(f, sid, "a", "dir/d", false);
   CHECK_CALL("fish mv onto a name in a refused listing", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(lstat(d.sub("fish-root/dir/d"), &st) == 0 && S_ISLNK(st.st_mode));
   CHECK(lstat(d.sub("fish-root/a"), &st) == 0);
   c = m_chmod(f, sid, "dir/f", "600");
   CHECK_CALL("fish chmod in a refused listing", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(stat(d.sub("fish-root/dir/f"), &st) == 0 && (st.st_mode & 07777) == 0644);
   c = m_mkdir(f, sid, "dir/new/deeper", true);
   CHECK_CALL("fish mkdir -p in a refused listing", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(lstat(d.sub("fish-root/dir/new"), &st) != 0);
   c = m_mv(f, sid, "b", "open/b", false);
   CHECK_CALL("fish mv into an empty readable directory", c, c.done());
   CHECK(stat(d.sub("fish-root/open/b"), &st) == 0);
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

static void test_hidden_links_are_not_changed()
{
   hidden_link_ftp_case();
   hidden_link_sftp_case();
   hidden_link_fish_case();
}

// mkdir with parents, where the protocol cannot do it and the path is walked: the last part must be a
// directory; an earlier one a directory or a link (the next mkdir proves it).
static void test_mkdir_parents_types()
{
   {
      Dirs d;
      assert(mkdir(d.sub("fish-root"), 0700) == 0);
      write_file(d.sub("fish-root/file"), "f");
      assert(mkdir(d.sub("fish-root/real"), 0700) == 0);
      assert(symlink("file", d.sub("fish-root/sl")) == 0);
      assert(symlink("missing", d.sub("fish-root/dangling")) == 0);
      assert(symlink("real", d.sub("fish-root/dl")) == 0);
      xstring script;
      make_fish_script(d, d.sub("fish-root"), script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      struct stat st;
      MutCall c = m_mkdir(f, sid, "sl", true);
      CHECK_CALL("fish mkdir -p over a link to a file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      CHECK(c.op.items_ok == 0);
      c = m_mkdir(f, sid, "dangling", true);
      CHECK_CALL("fish mkdir -p over a dangling link", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      CHECK(c.op.items_ok == 0 && lstat(d.sub("fish-root/dangling"), &st) == 0 && S_ISLNK(st.st_mode));
      c = m_mkdir(f, sid, "dl", true);   // the last part: a link, even to a directory, is no directory
      CHECK_CALL("fish mkdir -p over a link to a directory", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      c = m_mkdir(f, sid, "dl/sub/deeper", true);   // earlier parts: a link to a directory is fine
      CHECK_CALL("fish mkdir -p below a link to a directory", c, c.done());
      CHECK(stat(d.sub("fish-root/real/sub/deeper"), &st) == 0 && S_ISDIR(st.st_mode));
      c = m_mkdir(f, sid, "sl/sub", true);   // an earlier part that is a link to a file
      CHECK_CALL("fish mkdir -p below a link to a file", c, c.ran && c.op.state == LFTP_API_FS_FAILED && c.op.items_ok == 0);
      CHECK(lstat(d.sub("fish-root/file/sub"), &st) != 0);
      c = m_mkdir(f, sid, "file/sub", true);
      CHECK_CALL("fish mkdir -p below a file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      c = m_mkdir(f, sid, "real", true);
      CHECK_CALL("fish mkdir -p over a directory", c, c.done());
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
   {
      MockHttpServer srv;
      srv.tree.AddFile("/pub/a.txt", "a");
      srv.tree.AddDir("/pub/docs");
      srv.tree.AddFile("/pub/docs/keep", "k");
      srv.ListWithoutSlash("/pub/docs");
      srv.tree.AddFile("/pub/lnk", "listed as a file");
      srv.AddRedirect("/pub/lnk", 301, "/pub/lnk/");
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid;
      http_url(srv, "", "/pub/", url);
      open_session(f, url, sid);
      MutCall c = m_mkdir(f, sid, "docs", true);   // a collection that the index lists without a slash
      CHECK_CALL("http mkdir -p over a collection listed without a slash", c, c.done());
      c = m_mkdir(f, sid, "docs/new/deeper", true);
      CHECK_CALL("http mkdir -p below it", c, c.done());
      CHECK(srv.tree.IsDir("/pub/docs/new") && srv.tree.IsDir("/pub/docs/new/deeper") && srv.tree.Has("/pub/docs/keep"));
      c = m_mkdir(f, sid, "a.txt", true);
      CHECK_CALL("http mkdir -p over a plain file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      c = m_mkdir(f, sid, "a.txt/sub", true);
      CHECK_CALL("http mkdir -p below a plain file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      c = m_mkdir(f, sid, "lnk", true);
      CHECK_CALL("http mkdir -p over a redirect", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      CHECK(!srv.Saw("MKCOL /pub/a.txt") && !srv.Saw("MKCOL /pub/lnk") && !srv.Saw("MKCOL /pub/docs "));
      assert(f.sessions.CloseSession(sid, true).ok());
      f.fs.ReleaseSession(sid, true);
   }
}

// A change the server has confirmed while no tick ran is counted when the tick that
// follows also finds the time limit passed: the service settles the change first.
static void test_change_counted_before_timeout()
{
   MockFtpServer srv;
   ftp_tree(srv);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
   const char *paths[1] = { "b.txt" };
   lftp_api_fs_rm_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = 1;
   p.limits.timeout_ms = 1000;
   ApiFsOperation started;
   CHECK(f.fs.StartRm(sid, p, &started).ok());
   xstring id(S(started.op_id));
   for(int i = 0; i < PUMP_LIMIT && !srv.Saw("DELE b.txt"); i++)
      pump(f);
   CHECK(srv.Saw("DELE b.txt"));
   usleep(1300000);   // the reply waits in the socket, the time limit passes
   f.servers.Step();
   SMTask::Schedule();
   f.fs.TickOperations();
   ApiFsOperation op;
   CHECK(f.fs.GetOperation(id, &op).ok());
   if(op.state != LFTP_API_FS_FAILED || op.error_code != LFTP_API_ERR_TIMEOUT || op.items_ok != 1)
      (void)fprintf(stderr, "state %d error %d ok %ld failed %ld\n", static_cast<int>(op.state),
                    static_cast<int>(op.error_code), op.items_ok, op.items_failed);
   CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT && op.items_ok == 1);
   CHECK(!exists_in(srv, "/home/alice/b.txt"));
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

// ---------------------------------------------------------------------------
// Recursive and pattern changes (rm -r, mrm, mmv, chmod -R)
// ---------------------------------------------------------------------------

// One such call: the record of the operation and its item errors as "\npath code\n" lines.
struct ScanRun {
   ApiStatus st;
   ApiFsOperation op;
   xstring errors;
   lftp_api_err_t code() const { return st.ok() ? op.error_code : st.code; }
};

static void finish_run(RemoteFixture &f, ScanRun &r, const ApiFsOperation &started, lftp_api_fs_op_kind_t kind)
{
   r.errors.set("\n");
   if(!r.st.ok())
      return;
   CHECK(started.state == LFTP_API_FS_RUNNING && started.kind == kind);
   xstring id(S(started.op_id));
   r.op = wait_op(f, id);
   xarray_p<ApiFsItemError> &list = error_scratch();
   assert(f.fs.GetItemErrors(id, list).ok());
   for(int i = 0; i < list.count(); i++)
      r.errors.appendf("%s %d\n", S(list[i]->path), static_cast<int>(list[i]->code));
   assert(f.fs.ReleaseOperation(id).ok());
}

static bool has_error(const ScanRun &r, const char *path, lftp_api_err_t code)
{
   xstring line;
   line.setf("\n%s %d\n", path, static_cast<int>(code));
   return strstr(r.errors.get(), line.get()) != 0;
}

static void show_run(const ScanRun &r)
{
   (void)fprintf(stderr, "Start %d \"%s\", state %d, code %d \"%s\", ok %ld failed %ld\nitems:%s",
                 static_cast<int>(r.st.code), S(r.st.message), static_cast<int>(r.op.state),
                 static_cast<int>(r.op.error_code), S(r.op.error_message), r.op.items_ok, r.op.items_failed,
                 r.errors.get());
}

static bool run_done(const ScanRun &r, long ok)
{
   return r.st.ok() && r.op.state == LFTP_API_FS_DONE && r.op.items_ok == ok && r.op.items_failed == 0;
}

static bool run_failed(const ScanRun &r, lftp_api_err_t code, long ok, long failed)
{
   return r.st.ok() && r.op.state == LFTP_API_FS_FAILED && r.op.error_code == code && r.op.items_ok == ok
          && r.op.items_failed == failed;
}

#define CHECK_RUN(run, cond) \
   do { \
      if(!(cond)) \
         show_run(run); \
      CHECK(cond); \
   } while(0)

static void s_chmod(RemoteFixture &f, const char *sid, ScanRun &r, const char *path, const char *mode,
                    const char *path2 = 0);

// A server's chmod follows a link, and an FTP listing can drop a leading space: the link " f" is
// then read as "f", and a line for a file " f" may be forged. The mode of such a name is not
// changed, over FTP; a FISH server is asked itself.
static void test_ftp_chmod_leading_space()
{
   MockFtpServer srv;
   srv.chmod_follows = true;
   srv.tree.AddFile("/home/alice/a.txt", "a", 0640);
   srv.tree.AddLink("/home/alice/ f", "a.txt")->hidden = true;
   srv.tree.AddRaw("/home/alice", " f");   // listed as a plain file
   srv.tree.AddFile("/home/alice/dir/ g", "g", 0640);
   srv.tree.AddFile("/home/alice/dir/h", "h", 0640);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
   static const char *const modes[] = { "600", "g+w" };
   for(size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
      MutCall c = m_chmod(f, sid, " f", modes[i]);
      CHECK_CALL(modes[i], c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   }
   const MockNode *a = srv.tree.Find("/home/alice/a.txt");
   CHECK(a != 0 && (a->mode & 07777) == 0640 && !ftp_command(srv, "SITE"));
   ScanRun r;
   s_chmod(f, sid, r, "dir", "700");
   CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_FAILED
                   && has_error(r, "dir/ g", LFTP_API_ERR_REMOTE_PROTOCOL));
   const MockNode *g = srv.tree.Find("/home/alice/dir/ g");
   const MockNode *h = srv.tree.Find("/home/alice/dir/h");
   CHECK(g != 0 && (g->mode & 07777) == 0640);
   CHECK(h != 0 && (h->mode & 07777) == 0700);
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

static void s_rm(RemoteFixture &f, const char *sid, ScanRun &r, const char *path, bool patterns, bool recursive,
                 long max_entries = 0, const char *path2 = 0)
{
   const char *paths[2] = { path, path2 };
   lftp_api_fs_rm_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = path2 ? 2 : 1;
   p.patterns = patterns ? 1 : 0;
   p.recursive = recursive ? 1 : 0;
   p.limits.max_entries = max_entries;
   ApiFsOperation started;
   r.st = f.fs.StartRm(sid, p, &started);
   finish_run(f, r, started, LFTP_API_FS_RM);
}

static void s_chmod(RemoteFixture &f, const char *sid, ScanRun &r, const char *path, const char *mode,
                    const char *path2)
{
   const char *paths[2] = { path, path2 };
   lftp_api_fs_chmod_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = path2 ? 2 : 1;
   p.mode = mode;
   p.recursive = 1;
   ApiFsOperation started;
   r.st = f.fs.StartChmod(sid, p, &started);
   finish_run(f, r, started, LFTP_API_FS_CHMOD);
}

static void s_mmv(RemoteFixture &f, const char *sid, ScanRun &r, const char *pattern, const char *dest,
                  bool overwrite = false, const char *pattern2 = 0)
{
   const char *patterns[2] = { pattern, pattern2 };
   lftp_api_fs_mmv_params_t p;
   memset(&p, 0, sizeof(p));
   p.patterns = patterns;
   p.pattern_count = pattern2 ? 2 : 1;
   p.dest_dir = dest;
   p.overwrite = overwrite ? 1 : 0;
   ApiFsOperation started;
   r.st = f.fs.StartMmv(sid, p, &started);
   finish_run(f, r, started, LFTP_API_FS_MMV);
}

static void close_session(RemoteFixture &f, const char *sid)
{
   assert(f.sessions.CloseSession(sid, true).ok());
   f.fs.ReleaseSession(sid, true);
}

static void open_alice(RemoteFixture &f, MockFtpServer &srv, xstring &sid)
{
   f.servers.ftp = &srv;
   xstring url;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
}

static void change_tree(MockFtpServer &srv)
{
   srv.tree.AddFile("/home/alice/tree/a", "a");
   srv.tree.AddFile("/home/alice/tree/.hid", "h");
   srv.tree.AddFile("/home/alice/tree/sub/c", "c");
   srv.tree.AddLink("/home/alice/tree/dl", "/home/alice/keep");
   srv.tree.AddLink("/home/alice/tree/fl", "../keep/precious");
   srv.tree.AddFile("/home/alice/keep/precious", "p");
}

static void test_ftp_recursive_rm()
{
   MockFtpServer srv;
   change_tree(srv);
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   ScanRun r;
   // a link to a directory goes; what the directory holds stays
   static const char *const how[] = { "dlink", "dli*", "dli?k" };
   for(int i = 0; i < 3; i++) {
      srv.tree.AddLink("/home/alice/dlink", "keep");
      s_rm(f, sid, r, how[i], i > 0, i != 1);
      CHECK_RUN(r, run_done(r, 1));
      CHECK(!exists_in(srv, "/home/alice/dlink") && exists_in(srv, "/home/alice/keep/precious"));
   }
   CHECK(!ftp_command(srv, "RMD"));
   s_rm(f, sid, r, "tree", false, true);
   CHECK_RUN(r, run_done(r, 7));
   CHECK(!exists_in(srv, "/home/alice/tree") && !exists_in(srv, "/home/alice/tree/.hid"));
   CHECK(exists_in(srv, "/home/alice/keep/precious"));
   close_session(f, sid);
}

static void test_ftp_recursive_refusals()
{
   MockFtpServer srv;
   change_tree(srv);
   srv.tree.AddFile("/home/alice/h/x", "x");
   srv.tree.AddFile("/home/alice/h/sub/y", "y");
   // the listing parser of core drops a name with a slash (the API never sees it); a
   // carriage return gets through, and such a name cannot be sent
   srv.tree.AddRaw("/home/alice/h/sub", "../evil");
   srv.tree.AddRaw("/home/alice/h/sub", "a\rZZZ");
   srv.tree.AddFile("/home/alice/h2/z", "z");
   srv.tree.AddRaw("/home/alice/h2", "../evil");
   srv.tree.AddFile("/home/alice/v/[x]/inner", "i");
   srv.tree.AddFile("/home/alice/v/[y]", "y");
   srv.tree.AddFile("/home/alice/v/ok", "o");
   srv.tree.AddLink("/home/alice/hd", "keep");
   srv.tree.Find("/home/alice/hd")->hidden = true;
   srv.tree.AddFile("/home/alice/hf", "h");
   srv.tree.Find("/home/alice/hf")->hidden = true;
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   ScanRun r;
   // a name the parent's listing leaves out has no known type: nothing is sent
   static const char *const hidden[] = { "hd", "hf" };
   for(int i = 0; i < 2; i++) {
      s_rm(f, sid, r, hidden[i], false, true);
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 0));
      s_chmod(f, sid, r, hidden[i], "700");
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 0));
   }
   s_rm(f, sid, r, "nothing", false, true);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   // a cut, a pattern without a match, a match with a VMS name: nothing is changed
   s_rm(f, sid, r, "tree", false, true, 3);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_PAYLOAD_TOO_LARGE, 0, 0));
   s_rm(f, sid, r, "tree/a", true, false, 0, "tree/zz*");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_rm(f, sid, r, "v/*", true, true);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_CONFLICT, 0, 0));
   CHECK(!ftp_changed(srv));
   // a name that cannot be sent: an item error for its directory, which stays with its parents
   s_rm(f, sid, r, "h", false, true);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_INVALID_ARGUMENT, 2, 3));
   CHECK(has_error(r, "h/sub", LFTP_API_ERR_INVALID_ARGUMENT) && has_error(r, "h/sub", LFTP_API_ERR_CONFLICT));
   CHECK(has_error(r, "h", LFTP_API_ERR_CONFLICT));
   CHECK(!srv.Saw("ZZZ") && !exists_in(srv, "/home/alice/h/x") && !exists_in(srv, "/home/alice/h/sub/y"));
   CHECK(srv.tree.IsDir("/home/alice/h/sub") && !srv.Saw("RMD sub"));
   // the dropped name: the server itself refuses to remove the directory that holds it
   s_rm(f, sid, r, "h2", false, true);
   CHECK_RUN(r, r.op.state == LFTP_API_FS_FAILED && r.op.items_ok == 1 && r.op.items_failed == 1);
   CHECK(!srv.Saw("evil") && srv.tree.IsDir("/home/alice/h2") && !exists_in(srv, "/home/alice/h2/z"));
   // inside a tree a VMS-like name is a failed item and is never sent
   s_rm(f, sid, r, "v", false, true);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_CONFLICT, 1, 3));
   CHECK(!srv.Saw("[x]") && !srv.Saw("[y]") && !exists_in(srv, "/home/alice/v/ok"));
   CHECK(exists_in(srv, "/home/alice/v/[x]/inner") && exists_in(srv, "/home/alice/v/[y]"));
   // a directory that cannot be listed: its siblings are removed, its parents stay
   srv.deny_path.set("/home/alice/tree/sub");
   s_chmod(f, sid, r, "tree", "700");
   CHECK_RUN(r, r.op.state == LFTP_API_FS_FAILED && r.op.items_ok == 2 && r.op.items_failed == 2);
   CHECK(has_error(r, "tree", LFTP_API_ERR_CONFLICT) && !srv.Saw("CHMOD 700 tree"));
   s_rm(f, sid, r, "tree", false, true);
   CHECK_RUN(r, r.op.state == LFTP_API_FS_FAILED && r.op.items_ok == 4 && r.op.items_failed == 2);
   CHECK(has_error(r, "tree", LFTP_API_ERR_CONFLICT));
   CHECK(exists_in(srv, "/home/alice/tree/sub/c") && !exists_in(srv, "/home/alice/tree/a"));
   CHECK(exists_in(srv, "/home/alice/keep/precious"));
   close_session(f, sid);
}

// A listing through the backend; the caller owns the set.
static FileSet *backend_list(RemoteFsBackend &b, MockFtpServer &srv, const char *dir, bool refresh)
{
   const ApiStatus started = b.StartList(dir, false, refresh, 0);
   assert(started.ok());
   for(int i = 0; i < PUMP_LIMIT; i++) {
      srv.Step();
      SMTask::Schedule();
      SMTask::CollectGarbage();
      srv.Step();
      usleep(300);
      ApiStatus err;
      const fs_poll_t r = b.Poll(&err);
      if(r == FS_PENDING)
         continue;
      assert(r == FS_READY);
      bool was_directory = false;
      FileSet *set = b.TakeList(&was_directory);
      assert(set != 0 && was_directory);
      return set;
   }
   fail_wait("a listing of the backend");
   return 0;
}

// Forged DOS lines in the majority: the DOS parser is chosen and drops the real
// lines, the link "x" among them.
static void majority_tree(MockFtpServer &srv)
{
   srv.nlst_names = true;
   srv.tree.AddFile("/home/alice/keep/precious", "p");
   srv.tree.AddFile("/home/alice/t/real", "r", 0644);
   srv.tree.AddFile("/home/alice/t/0", "0")->hidden = true;
   xstring name;
   name.set("0");
   for(int i = 0; i < 8; i++)
      name.append("\r\n07-13-98  09:06PM       <DIR>          x");
   srv.tree.AddRaw("/home/alice/t", name);
   srv.tree.AddLink("/home/alice/t/x", "/home/alice/keep");
}

// The mark of a listing with rejected lines, also from the cache, and what a
// walk that changes things does with it.
static void test_ftp_rejected_lines()
{
   for(int mlsd = 0; mlsd < 2; mlsd++) {
      MockFtpServer srv;
      srv.mlsd = (mlsd != 0);
      majority_tree(srv);
      // more rejected lines than a parser is given up for
      xstring junk;
      junk.set("0");
      for(int i = 0; i < 20; i++)
         junk.append("\r\njunk");
      srv.tree.AddFile("/home/alice/j/0", "0")->hidden = true;
      srv.tree.AddRaw("/home/alice/j", junk);
      srv.tree.AddFile("/home/alice/good/g", "g");

      xstring url;
      ftp_url(srv, "alice", "goodpass", url);
      ParsedURL u(url);
      RemoteFsBackend backend(FileAccess::New(&u));
      static const char *const dirs[] = { "t", "j", "good" };
      for(int i = 0; i < 3; i++) {
         const bool marked = (i < 2);
         const int before = srv.accepted + static_cast<int>(srv.log.length());
         Ref<FileSet> fresh(backend_list(backend, srv, dirs[i], true));
         CHECK(fresh->HasRejectedLines() == marked);
         CHECK(before < srv.accepted + static_cast<int>(srv.log.length()));
         const size_t asked = srv.log.length();
         Ref<FileSet> cached(backend_list(backend, srv, dirs[i], false));
         CHECK(cached->HasRejectedLines() == marked);
         // the second one came from the cache
         CHECK(!strstr(srv.log.get() + asked, "LIST") && !strstr(srv.log.get() + asked, "MLSD"));
      }
   }
   MockFtpServer srv;
   majority_tree(srv);
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   ScanRun r;
   static const char *const paths[] = { "t", "t/*" };
   for(int i = 0; i < 2; i++) {
      s_rm(f, sid, r, paths[i], i > 0, true);
      CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_FAILED && r.op.items_ok == 0);
      CHECK(!ftp_changed(srv));
   }
   s_chmod(f, sid, r, "t", "700");
   CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_FAILED);
   CHECK(!ftp_command(srv, "SITE"));
   CHECK(exists_in(srv, "/home/alice/keep/precious") && exists_in(srv, "/home/alice/t/real"));
   // below the path which was named
   srv.tree.AddFile("/home/alice/top/good", "g");
   xstring name;
   name.set("0");
   for(int i = 0; i < 8; i++)
      name.append("\r\n07-13-98  09:06PM       <DIR>          x");
   srv.tree.AddFile("/home/alice/top/u/0", "0")->hidden = true;
   srv.tree.AddRaw("/home/alice/top/u", name);
   srv.tree.AddLink("/home/alice/top/u/x", "/home/alice/keep");
   s_rm(f, sid, r, "top", false, true);
   CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_FAILED && has_error(r, "top/u", LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(exists_in(srv, "/home/alice/keep/precious") && exists_in(srv, "/home/alice/top/u"));
   close_session(f, sid);
}

// A single chmod takes the type of the name from its parent's listing: a marked
// one may call a link a directory.
static void test_ftp_rejected_lines_single_chmod()
{
   MockFtpServer srv;
   srv.chmod_follows = true;
   majority_tree(srv);
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   const MockNode *keep = srv.tree.Find("/home/alice/keep");
   CHECK(keep != 0);
   const unsigned mode = keep ? keep->mode : 0;
   MutCall c = m_chmod(f, sid, "t/x", "700");
   CHECK_CALL("t/x", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(!ftp_command(srv, "SITE") && keep && keep->mode == mode);
   close_session(f, sid);
}

// The same for a recursive change of one entry of a marked listing.
static void test_ftp_rejected_lines_named_entry()
{
   MockFtpServer srv;
   srv.chmod_follows = true;
   srv.follow_parents = true;
   majority_tree(srv);
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   const MockNode *keep = srv.tree.Find("/home/alice/keep");
   CHECK(keep != 0);
   const unsigned mode = keep ? keep->mode : 0;
   ScanRun r;
   s_rm(f, sid, r, "t/x", false, true);
   CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_FAILED && r.op.items_ok == 0);
   CHECK(!ftp_changed(srv) && exists_in(srv, "/home/alice/keep/precious"));
   s_chmod(f, sid, r, "t/x", "700");
   CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_FAILED);
   CHECK(!ftp_command(srv, "SITE") && srv.tree.Find("/home/alice/keep")->mode == mode);
   // what the listing calls a file can still be removed
   srv.tree.AddFile("/home/alice/one/good", "g");
   srv.tree.AddFile("/home/alice/one/0", "0")->hidden = true;
   srv.tree.AddRaw("/home/alice/one", "0\r\njunk");
   s_rm(f, sid, r, "one/good", false, true);
   CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_DONE);
   CHECK(!exists_in(srv, "/home/alice/one/good"));
   close_session(f, sid);
}

static void test_ftp_recursive_protects_the_home()
{
   for(int i = 0; i < 6; i++) {
      MockFtpServer srv;
      change_tree(srv);
      RemoteFixture f;
      xstring sid;
      open_alice(f, srv, sid);
      ScanRun r;
      if(i == 0)
         s_rm(f, sid, r, "/home/alice", false, true);
      else if(i == 1)
         s_rm(f, sid, r, "/home/*", true, true);
      else if(i == 2)
         s_rm(f, sid, r, "/home/al*", true, false);
      else if(i == 3)
         s_chmod(f, sid, r, "/home", "700");
      else if(i == 4)
         s_mmv(f, sid, r, "/home/*", "/srv");
      else
         s_rm(f, sid, r, "/home/alice/", true, true);
      CHECK_RUN(r, r.code() == LFTP_API_ERR_INVALID_ARGUMENT && r.st.ok());
      CHECK(!ftp_changed(srv));
      close_session(f, sid);
   }
}

static void test_ftp_mmv()
{
   MockFtpServer srv;
   change_tree(srv);
   srv.tree.AddFile("/home/alice/src/a", "a");
   srv.tree.AddFile("/home/alice/src/b", "b");
   srv.tree.AddFile("/home/alice/src/c", "c");
   srv.tree.AddFile("/home/alice/src2/a", "a2");
   srv.tree.AddFile("/home/alice/dest/b", "hidden");
   srv.tree.Find("/home/alice/dest/b")->hidden = true;
   srv.tree.AddLink("/home/alice/dest/c", "../keep/precious");
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   ScanRun r;
   // the destination has to be a directory, and the match may not be it or hold it
   s_mmv(f, sid, r, "src/*", "nodir");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_mmv(f, sid, r, "src/*", "keep/precious");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_INVALID_ARGUMENT, 0, 0));
   s_mmv(f, sid, r, "tre*", "tree/sub");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_INVALID_ARGUMENT, 0, 1));
   CHECK(!ftp_changed(srv));
   s_mmv(f, sid, r, "~/src/*", "dest");
   CHECK_RUN(r, !r.st.ok() && r.st.code == LFTP_API_ERR_INVALID_ARGUMENT);
   s_mmv(f, sid, r, "src/*", "~/dest");
   CHECK_RUN(r, !r.st.ok() && r.st.code == LFTP_API_ERR_INVALID_ARGUMENT);
   // a hidden target and a link are never replaced; a name sent once is taken
   s_mmv(f, sid, r, "src/*", "dest", true, "src2/a");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_CONFLICT, 1, 3));
   CHECK(has_error(r, "src/b", LFTP_API_ERR_CONFLICT) && has_error(r, "src/c", LFTP_API_ERR_CONFLICT)
         && has_error(r, "src2/a", LFTP_API_ERR_CONFLICT));
   CHECK(exists_in(srv, "/home/alice/dest/a") && !exists_in(srv, "/home/alice/src/a"));
   CHECK(exists_in(srv, "/home/alice/src/b") && exists_in(srv, "/home/alice/src/c") && exists_in(srv, "/home/alice/src2/a"));
   const MockNode *c = srv.tree.Find("/home/alice/dest/c");
   CHECK(c && c->kind == MockNode::LINK_NODE);
   CHECK(srv.Count("RNFR") == 1);
   close_session(f, sid);
}

static void test_sftp_recursive()
{
   Dirs d;
   set_sftp_program("tree", d.sub("sftp.log"));
   {
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "sftp", sid);
      ScanRun r;
      s_rm(f, sid, r, "dlink", false, true);
      CHECK_RUN(r, run_done(r, 1));
      s_rm(f, sid, r, "clean", false, true);
      CHECK_RUN(r, run_done(r, 4));
      s_rm(f, sid, r, "tree", false, true);
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_INVALID_ARGUMENT, 5, 2));
      CHECK(has_error(r, "tree", LFTP_API_ERR_INVALID_ARGUMENT) && has_error(r, "tree", LFTP_API_ERR_CONFLICT));
      s_mmv(f, sid, r, "mv/*", "dest");
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_CONFLICT, 1, 1));
      close_session(f, sid);
   }
   {
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "sftp", sid);   // a new server: the trees are there again
      ScanRun r;
      s_rm(f, sid, r, "dli*", true, false);
      CHECK_RUN(r, run_done(r, 1));
      s_rm(f, sid, r, "clean/*", true, true);
      CHECK_RUN(r, run_done(r, 3));
      close_session(f, sid);
   }
   xstring text;
   read_text(d.sub("sftp.log"), text);
   CHECK(strstr(text.get(), "REMOVE /home/test/dlink\n") && strstr(text.get(), "REMOVE /home/test/tree/dl\n"));
   CHECK(!strstr(text.get(), "OPENDIR /home/test/dlink") && !strstr(text.get(), "OPENDIR /home/test/tree/dl"));
   CHECK(!strstr(text.get(), "precious") && !strstr(text.get(), "a\\x0ab"));
   CHECK(strstr(text.get(), "RENAME /home/test/mv/m1\n") && !strstr(text.get(), "RENAME /home/test/mv/m2"));
   CHECK(!strstr(text.get(), "RMDIR /home/test/tree\n"));
}

// A directory on the way of a pattern that cannot be read is an item error; with no match at
// all its error is the operation's.
static void test_sftp_pattern_over_a_refused_directory()
{
   Dirs d;
   set_sftp_program("denied", d.sub("sftp.log"));
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "sftp", sid);
   const lftp_api_err_t denied = run_list(f, sid, list_params("locked"), id).error_code;
   CHECK(denied != LFTP_API_OK && denied != LFTP_API_ERR_NOT_FOUND);
   ScanRun r;
   s_rm(f, sid, r, "*/secret*", true, false);
   CHECK_RUN(r, run_failed(r, denied, 0, 0));
   s_rm(f, sid, r, "sub", false, true, 0, "locked");
   CHECK_RUN(r, run_failed(r, denied, 0, 0));
   xstring text;
   read_text(d.sub("sftp.log"), text);
   CHECK(!strstr(text.get(), "REMOVE") && !strstr(text.get(), "RMDIR"));
   s_rm(f, sid, r, "*/inner*", true, false);
   CHECK_RUN(r, run_failed(r, denied, 1, 1));
   CHECK(has_error(r, "locked", denied));
   close_session(f, sid);
}

static void fish_change_tree(const Dirs &d)
{
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   assert(mkdir(d.sub("fish-root/tree"), 0700) == 0);
   write_file(d.sub("fish-root/tree/a"), "a");
   assert(mkdir(d.sub("fish-root/tree/sub"), 0700) == 0);
   write_file(d.sub("fish-root/tree/sub/c"), "c");
   assert(symlink("../keep", d.sub("fish-root/tree/dl")) == 0);
   assert(mkdir(d.sub("fish-root/tree/no"), 0700) == 0);
   write_file(d.sub("fish-root/tree/no/n"), "n");
   assert(mkdir(d.sub("fish-root/keep"), 0700) == 0);
   write_file(d.sub("fish-root/keep/precious"), "p");
   write_file(d.sub("fish-root/x1"), "x");
}

static void test_fish_recursive()
{
   Dirs d;
   fish_change_tree(d);
   xstring script;
   make_fish_script_with_ls(d, d.sub("fish-root"),
      "#!/bin/sh\ncase \"$PWD:$*\" in */no:-la*|*-la*/no|*-la*/no/) echo \"ls: cannot open directory: Permission denied\" >&2; exit 2;; esac\n"
      "exec /bin/ls \"$@\"\n", script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "fish", sid);
   ScanRun r;
   struct stat st;
   static const char *const how[] = { "dlink", "dli*" };
   for(int i = 0; i < 2; i++) {
      assert(symlink("keep", d.sub("fish-root/dlink")) == 0);
      s_rm(f, sid, r, how[i], i > 0, i == 0);
      CHECK_RUN(r, run_done(r, 1));
      CHECK(lstat(d.sub("fish-root/dlink"), &st) != 0 && lstat(d.sub("fish-root/keep/precious"), &st) == 0);
   }
   // a refused base, a refused destination: nothing is changed
   s_rm(f, sid, r, "tree/no/*", true, false);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 0));
   s_mmv(f, sid, r, "x*", "tree/no");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 0));
   CHECK(lstat(d.sub("fish-root/x1"), &st) == 0);
   // a refused directory inside a tree
   s_chmod(f, sid, r, "tree", "750");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 3, 2));
   CHECK(has_error(r, "tree/no", LFTP_API_ERR_REMOTE_PROTOCOL) && has_error(r, "tree", LFTP_API_ERR_CONFLICT));
   CHECK(stat(d.sub("fish-root/tree/a"), &st) == 0 && (st.st_mode & 07777) == 0750);
   CHECK(stat(d.sub("fish-root/tree"), &st) == 0 && (st.st_mode & 07777) == 0700);
   CHECK(stat(d.sub("fish-root/keep"), &st) == 0 && (st.st_mode & 07777) == 0700);
   s_rm(f, sid, r, "tree", false, true);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 4, 2));
   CHECK(has_error(r, "tree/no", LFTP_API_ERR_REMOTE_PROTOCOL) && has_error(r, "tree", LFTP_API_ERR_CONFLICT));
   CHECK(lstat(d.sub("fish-root/tree/no/n"), &st) == 0 && lstat(d.sub("fish-root/tree/a"), &st) != 0);
   CHECK(lstat(d.sub("fish-root/tree/dl"), &st) != 0 && lstat(d.sub("fish-root/keep/precious"), &st) == 0);
   // the read-only walks report the refused directory too
   xstring op_id;
   ApiFsOperation walked = run_find(f, sid, "tree", op_id);
   CHECK(walked.items_failed == 1);
   walked = run_du(f, sid, "tree/no", op_id);
   CHECK(walked.state == LFTP_API_FS_FAILED && walked.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
   walked = run_glob(f, sid, "tree/no/*", op_id);
   CHECK(walked.state == LFTP_API_FS_FAILED && walked.error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
   close_session(f, sid);
}

static void test_fish_recursive_hidden_and_indented()
{
   {
      Dirs d;
      fish_change_tree(d);
      assert(symlink("keep", d.sub("fish-root/sl")) == 0);
      xstring script;
      make_fish_script_with_ls(d, d.sub("fish-root"),
         "#!/bin/sh\ncase \"$*\" in *-lLd*) exec /bin/ls \"$@\";; esac\n"
         "/bin/ls \"$@\" | sed -e '/ sl -> /d' -e '/^sl$/d'\n", script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      ScanRun r;
      s_rm(f, sid, r, "sl", false, true);
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 0));
      s_chmod(f, sid, r, "sl", "750");
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 0));
      struct stat st;
      CHECK(lstat(d.sub("fish-root/sl"), &st) == 0 && lstat(d.sub("fish-root/keep/precious"), &st) == 0);
      CHECK(stat(d.sub("fish-root/keep"), &st) == 0 && (st.st_mode & 07777) == 0700);
      close_session(f, sid);
   }
   {
      // an `ls` that indents every name, "." too: the names are not the real ones
      Dirs d;
      fish_change_tree(d);
      xstring script;
      make_fish_script_with_ls(d, d.sub("fish-root"),
         "#!/bin/sh\n/bin/ls \"$@\" | sed 's/\\([0-9][0-9]:[0-9][0-9]\\) /\\1  /'\n", script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      ScanRun r;
      s_rm(f, sid, r, "tree", false, true);
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 0));
      s_rm(f, sid, r, "tree/*", true, false);
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 0));
      MutCall c = m_chmod(f, sid, "tree/a", "600");
      CHECK_CALL("chmod with an indented parent listing", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
      struct stat st;
      CHECK(lstat(d.sub("fish-root/tree/a"), &st) == 0 && lstat(d.sub("fish-root/tree/sub/c"), &st) == 0);
      close_session(f, sid);
   }
}

// ---------------------------------------------------------------------------
// A listing is text that whoever creates files there can forge (a name with a
// line break is printed raw)
// ---------------------------------------------------------------------------

// fish-root/precious/keep.txt is what must survive; victim/ is what gets changed.
static void fish_trap_tree(const Dirs &d)
{
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   assert(mkdir(d.sub("fish-root/precious"), 0700) == 0);
   write_file(d.sub("fish-root/precious/keep.txt"), "keep");
   assert(chmod(d.sub("fish-root/precious/keep.txt"), 0600) == 0);
   assert(mkdir(d.sub("fish-root/victim"), 0700) == 0);
   assert(mkdir(d.sub("fish-root/victim/real"), 0700) == 0);
   write_file(d.sub("fish-root/victim/real/x"), "x");
   assert(mkdir(d.sub("fish-root/dest"), 0700) == 0);
}

// A link in victim/ with an old date, so that `ls` prints its year.
static void add_victim_link(const Dirs &d, const char *name, const char *target)
{
   xstring path;
   path.setf("%s/fish-root/victim/%s", d.root.get(), name);
   assert(symlink(target, path) == 0);
   struct timespec times[2];
   times[0].tv_sec = times[1].tv_sec = static_cast<time_t>(MOCK_MTIME);
   times[0].tv_nsec = times[1].tv_nsec = 0;
   assert(utimensat(AT_FDCWD, path, times, AT_SYMLINK_NOFOLLOW) == 0);
}

static void add_victim_file(const Dirs &d, const char *name)
{
   xstring path;
   path.setf("%s/fish-root/victim/%s", d.root.get(), name);
   write_file(path, "forged");
}

static bool sentinel_untouched(const Dirs &d)
{
   struct stat st;
   if(lstat(d.sub("fish-root/precious"), &st) != 0 || (st.st_mode & 07777) != 0700)
      return false;
   if(lstat(d.sub("fish-root/precious/keep.txt"), &st) != 0 || (st.st_mode & 07777) != 0600)
      return false;
   return lstat(d.sub("fish-root/dest/keep.txt"), &st) != 0;
}

enum trap_op_t { TRAP_RM, TRAP_CHMOD, TRAP_MRM, TRAP_MMV, TRAP_OPS };

// The four operations that walk victim/.
static void run_trap(RemoteFixture &f, const char *sid, ScanRun &r, int op)
{
   switch(op) {
   case TRAP_RM:
      s_rm(f, sid, r, "victim", false, true);
      break;
   case TRAP_CHMOD:
      s_chmod(f, sid, r, "victim", "750");
      break;
   case TRAP_MRM:
      s_rm(f, sid, r, "victim/*", true, true);
      break;
   default:
      s_mmv(f, sid, r, "victim/*/*", "dest");
      break;
   }
}

// Every operation ran, reports the entry at `link_path` and left the sentinel alone.
static void check_trapped(const ScanRun &r, const Dirs &d, const char *link_path, int op, int trap)
{
   const bool ok = r.st.ok() && r.op.state == LFTP_API_FS_FAILED && r.op.items_failed >= 1
                   && has_error(r, link_path, LFTP_API_ERR_REMOTE_PROTOCOL) && sentinel_untouched(d);
   if(!ok) {
      (void)fprintf(stderr, "trap %d, operation %d, sentinel %s\n", trap, op,
                    sentinel_untouched(d) ? "untouched" : "CHANGED");
      show_run(r);
   }
   CHECK(ok);
}

// An `ls` that puts one space, not two, before a year: lftp's parser then eats the
// first space of a name that starts with one.
static const char *const one_space_year_ls = "#!/bin/sh\n/bin/ls \"$@\" | sed 's/\\([0-9]\\)  \\(2020\\) /\\1 \\2 /'\n";

// The forged directory line and the real link it hides behind: the same name, a link
// whose name is cut at " -> ", and a link whose name loses its first space.
static void test_fish_forged_directory_line()
{
   static const struct {
      const char *link, *forged;
      bool odd_ls;
   } traps[] = {
      { "link", "a\ndrwxr-xr-x 2 u g 40 Jan  1  2020 link", false },
      { "a -> b", "0\ndrwxr-xr-x 2 u g 40 Jan  1  2020 a -> b", false },
      { " link", "a\ndrwxr-xr-x 2 u g 40 Jan  1 10:00  link", true },
   };
   for(int t = 0; t < 3; t++) {
      for(int op = 0; op < TRAP_OPS; op++) {
         Dirs d;
         fish_trap_tree(d);
         add_victim_link(d, traps[t].link, "../precious");
         add_victim_file(d, traps[t].forged);
         xstring script;
         if(traps[t].odd_ls)
            make_fish_script_with_ls(d, d.sub("fish-root"), one_space_year_ls, script);
         else
            make_fish_script(d, d.sub("fish-root"), script);
         set_fish_program(script);
         RemoteFixture f;
         xstring sid;
         open_mock_verified(f, "fish", sid);
         ScanRun r;
         run_trap(f, sid, r, op);
         xstring link_path;
         link_path.setf("victim/%s", traps[t].link);
         check_trapped(r, d, link_path, op, t);
         close_session(f, sid);
      }
   }
}

// The server itself is asked: here the listing simply lies about a link, so nothing
// in its text can tell.
static void test_fish_server_refuses_linked_directories()
{
   static const char *const link_as_dir = "#!/bin/sh\n/bin/ls \"$@\" | sed 's/^l\\(.*\\) -> .*$/d\\1/'\n";
   for(int op = 0; op < TRAP_OPS; op++) {
      Dirs d;
      fish_trap_tree(d);
      add_victim_link(d, "link", "../precious");
      xstring script;
      make_fish_script_with_ls(d, d.sub("fish-root"), link_as_dir, script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      ScanRun r;
      run_trap(f, sid, r, op);
      if(op == TRAP_MRM) {
         // a directory that a pattern matched and that cannot be read ends the
         // operation before anything is changed
         struct stat st;
         CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 0));
         CHECK(sentinel_untouched(d) && lstat(d.sub("fish-root/victim/real/x"), &st) == 0);
      } else {
         check_trapped(r, d, "victim/link", op, 0);
      }
      close_session(f, sid);
   }
   // the link itself as the start, after a read that has put its target's listing
   // into the cache; and a matched directory of a pattern
   Dirs d;
   fish_trap_tree(d);
   add_victim_link(d, "link", "../precious");
   xstring script;
   make_fish_script_with_ls(d, d.sub("fish-root"), link_as_dir, script);
   set_fish_program(script);
   assert(ResMgr::Set("cache:cache-empty-listings", 0, "yes") == 0);
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "fish", sid);
   ApiFsOperation listed = run_list(f, sid, list_params("victim/link"), id);
   CHECK(listed.state == LFTP_API_FS_DONE && listed.entry_count == 1);
   static const struct {
      const char *operand;
      bool pattern;
   } starts[] = { { "victim/link", false }, { "victim/link/", false }, { "victim/li*", true }, { "victim/li*/*", true } };
   for(size_t i = 0; i < sizeof(starts) / sizeof(starts[0]); i++) {
      ScanRun r;
      s_rm(f, sid, r, starts[i].operand, starts[i].pattern, true);
      const bool ok = r.st.ok() && r.op.state == LFTP_API_FS_FAILED && sentinel_untouched(d);
      if(!ok) {
         (void)fprintf(stderr, "operand %s\n", starts[i].operand);
         show_run(r);
      }
      CHECK(ok);
   }
   // the refusals have not become what a read of the link gives
   listed = run_list(f, sid, list_params("victim/link"), id);
   CHECK(listed.state == LFTP_API_FS_DONE && listed.entry_count == 1);
   close_session(f, sid);
   assert(ResMgr::Set("cache:cache-empty-listings", 0, "no") == 0);
}

// A chmod follows a link on the server: it is guarded there, single and recursive.
static void test_fish_chmod_never_follows()
{
   struct stat st;
   static const char *const link_as_file = "#!/bin/sh\n/bin/ls \"$@\" | sed 's/^l\\(.*\\) -> .*$/-\\1/'\n";
   // the forged line that makes the link look like a file
   {
      Dirs d;
      fish_trap_tree(d);
      add_victim_link(d, "link", "../precious/keep.txt");
      add_victim_file(d, "a\n-rwxr-xr-x 2 u g 40 Jan  1  2020 link");
      xstring script;
      make_fish_script(d, d.sub("fish-root"), script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      MutCall c = m_chmod(f, sid, "victim/link", "777");
      CHECK_CALL("chmod of a forged file line", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
      CHECK(sentinel_untouched(d));
      close_session(f, sid);
   }
   // a listing that lies: only the server can tell
   {
      Dirs d;
      fish_trap_tree(d);
      add_victim_link(d, "link", "../precious/keep.txt");
      xstring script;
      make_fish_script_with_ls(d, d.sub("fish-root"), link_as_file, script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      static const char *const modes[] = { "777", "go+r" };
      for(int i = 0; i < 2; i++) {
         MutCall c = m_chmod(f, sid, "victim/link", modes[i]);
         CHECK_CALL(modes[i], c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL) && c.op.items_ok == 0);
         CHECK(sentinel_untouched(d));
      }
      ScanRun r;
      s_chmod(f, sid, r, "victim", "750");
      CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_FAILED
                      && has_error(r, "victim/link", LFTP_API_ERR_REMOTE_PROTOCOL));
      CHECK(sentinel_untouched(d));
      // what is not a link is changed
      MutCall c = m_chmod(f, sid, "victim/real/x", "640");
      CHECK_CALL("chmod of a file", c, c.done());
      CHECK(stat(d.sub("fish-root/victim/real/x"), &st) == 0 && (st.st_mode & 07777) == 0640);
      close_session(f, sid);
   }
}

// A shell whose input or output goes through `filter`.
static void make_fish_script_piped(const Dirs &d, const char *dir_arg, const char *pipeline, xstring &script)
{
   xstring dir;
   dir.set(dir_arg);
   script.set(d.sub("fish-server.sh"));
   xstring body;
   body.setf("#!/bin/sh\necho FISH:\ncd '%s' || exit 1\n%s\n", dir.get(), pipeline);
   write_file(script, body);
   assert(chmod(script, 0700) == 0);
}

// The pipeline of a piped fish script in which the command line that matches `pattern` (of
// a "case") is replaced with `instead`, which holds no "'". A loop of the shell passes on
// each line as soon as it comes: BusyBox sed has no "-u".
static void replace_line(xstring &pipeline, const char *pattern, const char *instead)
{
   pipeline.setf("exec 7>&2\nwhile IFS= read -r line; do\n"
                 "   case $line in %s) line='%s' ;; esac\n"
                 "   printf '%%s\\n' \"$line\"\n"
                 "done | /bin/sh", pattern, instead);
}

// --split-marker: copies stdin to stdout, and stops inside every "### 200" line, so
// that the client reads it in pieces.
static int split_marker_main()
{
   char buf[4096];
   for(;;) {
      const ssize_t n = read(0, buf, sizeof(buf) - 1);
      if(n <= 0)
         return 0;
      buf[n] = 0;
      ssize_t done = 0;
      const char *mark = buf;
      while((mark = strstr(mark, "### 200 ")) != 0) {
         static const int cuts[] = { 2, 20 };
         for(int i = 0; i < 2; i++) {
            const ssize_t upto = (mark - buf) + cuts[i];
            if(upto > n || upto <= done)
               continue;
            if(write(1, buf + done, static_cast<size_t>(upto - done)) < 0)
               return 1;
            done = upto;
            usleep(50000);
         }
         mark += 8;
      }
      if(write(1, buf + done, static_cast<size_t>(n - done)) < 0)
         return 1;
   }
}

static const char *const marker_names[] = { "a.tmp", "b### 200.tmp", "c.tmp", "d.tmp" };
// names with a whole marker line in them, one that looks like a marker with a token
static const char *const marker_lines[] = { "b\n### 200", "b\n### 200 0123456789abcdef0123456789abcdef" };

static void fish_marker_tree(const Dirs &d)
{
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   xstring path;
   for(size_t i = 0; i < sizeof(marker_names) / sizeof(marker_names[0]); i++) {
      path.setf("%s/fish-root/%s", d.root.get(), marker_names[i]);
      write_file(path, "x");
   }
   for(size_t i = 0; i < sizeof(marker_lines) / sizeof(marker_lines[0]); i++) {
      path.setf("%s/fish-root/%s", d.root.get(), marker_lines[i]);
      write_file(path, "x");
   }
}

static void check_whole_listing(RemoteFixture &f, const char *sid, const Dirs &d)
{
   xstring id;
   ApiFsOperation done = run_list(f, sid, list_params(0, false, true), id);
   CHECK(done.state == LFTP_API_FS_DONE);
   xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
   for(size_t i = 0; i < sizeof(marker_names) / sizeof(marker_names[0]); i++)
      CHECK(find_entry(list, marker_names[i]) != 0);
   ScanRun r;
   s_rm(f, sid, r, "*.tmp", true, false);
   CHECK_RUN(r, run_done(r, 4));
   struct stat st;
   xstring path;
   for(size_t i = 0; i < sizeof(marker_names) / sizeof(marker_names[0]); i++) {
      path.setf("%s/fish-root/%s", d.root.get(), marker_names[i]);
      CHECK(lstat(path, &st) != 0);
   }
}

static void test_fish_end_marker()
{
   for(int split = 0; split < 2; split++) {
      Dirs d;
      fish_marker_tree(d);
      xstring script;
      if(split) {
         xstring pipeline;
         pipeline.setf("/bin/sh | '%s' --split-marker", g_self);
         make_fish_script_piped(d, d.sub("fish-root"), pipeline, script);
      } else {
         make_fish_script(d, d.sub("fish-root"), script);
      }
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      check_whole_listing(f, sid, d);
      close_session(f, sid);
   }
}

// The setting that turns the marker off is for the command line: the API marks its
// listings whatever it says, and takes none from the cache then.
static void test_fish_end_marker_whatever_setting()
{
   Dirs d;
   fish_marker_tree(d);
   xstring script;
   make_fish_script(d, d.sub("fish-root"), script);
   set_fish_program(script);
   (void)ResMgr::Set("fish:use-list-marker", 0, "no");
   {
      RemoteFixture f;
      xstring sid, id;
      open_mock_verified(f, "fish", sid);
      // a listing in the cache may have been made without the marker
      ApiFsOperation done = run_list(f, sid, list_params(0), id);
      const long count = done.entry_count;
      write_file(d.sub("fish-root/later"), "x");
      done = run_list(f, sid, list_params(0), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == count + 1);
      check_whole_listing(f, sid, d);
      close_session(f, sid);
   }
   (void)ResMgr::Set("fish:use-list-marker", 0, static_cast<const char *>(0));
}

// Rewrites the script of make_fish_script_with_ls: the shell's parent says nothing about
// its end (a real ssh does not print "Killed"), and only `says`, where it is not empty,
// reaches the terminal then, as ssh reports a lost connection.
static void quiet_fish_script(const Dirs &d, const char *says, const char *script)
{
   xstring body, last("");
   if(says[0])
      last.setf("echo '%s' >&7\nsleep 0.2\n", says);
   body.setf("#!/bin/sh\necho FISH:\ncd '%s/fish-root' || exit 1\nPATH='%s/fake-bin':\"$PATH\"\nexport PATH\n"
             "exec 7>&2 2>/dev/null\n(exec /bin/sh)\n%s", d.root.get(), d.root.get(), last.get());
   write_file(script, body);
}

// The connection ends in the middle of a listing: what came before is not a listing,
// also when a second try would go on where the first one stopped.
static void test_fish_cut_listing_is_an_error()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   assert(mkdir(d.sub("fish-root/sub"), 0700) == 0);
   write_file(d.sub("fish-root/sub/a"), "a");
   write_file(d.sub("fish-root/sub/b"), "b");
   write_file(d.sub("fish-root/sub/c"), "c");
   xstring mark, ls_body, script;
   mark.set(d.sub("cut-once"));
   ls_body.setf("#!/bin/sh\ncase \"$PWD\" in */sub) if [ ! -f '%s' ]; then : > '%s'; /bin/ls \"$@\" | head -4; "
                "sleep 1; kill -9 $PPID; exit; fi;; esac\nexec /bin/ls \"$@\"\n", mark.get(), mark.get());
   make_fish_script_with_ls(d, d.sub("fish-root"), ls_body, script);
   quiet_fish_script(d, "", script);
   set_fish_program(script);
   (void)ResMgr::Set("net:max-retries", 0, "5");
   (void)ResMgr::Set("net:reconnect-interval-base", 0, "1");
   {
      RemoteFixture f;
      xstring sid, id;
      open_mock_verified(f, "fish", sid);
      ApiFsOperation done = run_list(f, sid, list_params("sub"), id);
      CHECK(done.state == LFTP_API_FS_FAILED);
      done = run_list(f, sid, list_params("sub", false, true), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 3);
      close_session(f, sid);
   }
   // cut before anything of it arrived: the listing is simply asked for again,
   // and the marker of the first request is forgotten with its connection
   {
      assert(unlink(mark) == 0);
      ls_body.setf("#!/bin/sh\ncase \"$PWD\" in */sub) if [ ! -f '%s' ]; then : > '%s'; kill -9 $PPID; exit; fi;; esac\n"
                   "exec /bin/ls \"$@\"\n", mark.get(), mark.get());
      xstring ls_path;
      ls_path.set(d.sub("fake-bin/ls"));
      write_file(ls_path, ls_body);
      RemoteFixture f;
      xstring sid, id;
      open_mock_verified(f, "fish", sid);
      ApiFsOperation done = run_list(f, sid, list_params("sub"), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 3);
      CHECK(access(mark, F_OK) == 0);
      close_session(f, sid);
   }
   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:reconnect-interval-base", 0, static_cast<const char *>(0));
}

static const char *const terminal_says = "Connection to mock closed by remote host.";

// The connection ends each time `sub` is listed, with and without a word on the terminal,
// before and after a part of the listing: an error, never "nothing there".
static void test_fish_dropped_listing()
{
   static const char *const says[] = { terminal_says, "" };
   static const char *const before[] = { "", "/bin/ls \"$@\" | head -5; sleep 0.3;" };
   static const char *const ops[] = { "list", "glob", "find", "mrm" };
   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:reconnect-interval-base", 0, "1");
   for(int s = 0; s < 2; s++) for(int when = 0; when < 2; when++) for(int op = 0; op < 4; op++) {
      Dirs d;
      assert(mkdir(d.sub("fish-root"), 0700) == 0);
      assert(mkdir(d.sub("fish-root/sub"), 0700) == 0);
      xstring path;
      for(int i = 0; i < 6; i++) {
         path.setf("%s/fish-root/sub/f%d.tmp", d.root.get(), i);
         write_file(path, "x");
      }
      xstring ls_body, script;
      ls_body.setf("#!/bin/sh\ncase \"$PWD\" in */sub) %s kill -9 $PPID; exit;; esac\nexec /bin/ls \"$@\"\n",
                   before[when]);
      make_fish_script_with_ls(d, d.sub("fish-root"), ls_body, script);
      quiet_fish_script(d, says[s], script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid, id;
      open_mock_verified(f, "fish", sid);
      ScanRun r;
      if(op == 0)
         r.op = run_list(f, sid, list_params("sub"), id);
      else if(op == 1)
         r.op = run_glob(f, sid, "sub/*.tmp", id);
      else if(op == 2)
         r.op = run_find(f, sid, "sub", id);
      else
         s_rm(f, sid, r, "sub/*.tmp", true, false);
      int left = 0;
      struct stat st;
      for(int i = 0; i < 6; i++) {
         path.setf("%s/fish-root/sub/f%d.tmp", d.root.get(), i);
         if(lstat(path, &st) == 0)
            left++;
      }
      const bool ok = r.st.ok() && r.op.state == LFTP_API_FS_FAILED && r.op.error_code == LFTP_API_ERR_REMOTE_PROTOCOL
                      && left == 6;
      if(!ok) {
         (void)fprintf(stderr, "drop %d, after data %d, %s: state %d code %d entries %ld left %d\n", s, when, ops[op],
                       static_cast<int>(r.op.state), static_cast<int>(r.op.error_code), r.op.entry_count, left);
         show_run(r);
      }
      CHECK(ok);
      close_session(f, sid);
   }
   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:reconnect-interval-base", 0, static_cast<const char *>(0));
}

// The same while the "cd" before the listing is unanswered: at the first one, into `sub`,
// and at a later one, into `sub/nested`.
static void test_fish_dropped_cd()
{
   static const char *const ops[] = { "glob", "list", "mrm", "mmv", "rm -r", "chmod -R" };
   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:reconnect-interval-base", 0, "1");
   for(int nested = 0; nested < 2; nested++) for(int op = 0; op < 6; op++) {
      Dirs d;
      assert(mkdir(d.sub("fish-root"), 0700) == 0);
      assert(mkdir(d.sub("fish-root/dest"), 0700) == 0);
      assert(mkdir(d.sub("fish-root/sub"), 0700) == 0);
      assert(mkdir(d.sub("fish-root/sub/nested"), 0700) == 0);
      write_file(d.sub("fish-root/sub/f.tmp"), "x");
      write_file(d.sub("fish-root/sub/nested/g.tmp"), "x");
      assert(chmod(d.sub("fish-root/sub/f.tmp"), 0600) == 0);
      assert(chmod(d.sub("fish-root/sub/nested/g.tmp"), 0600) == 0);
      xstring script, pipeline, pattern_line, instead;
      pattern_line.setf("'cd '*'%s; echo'*", nested ? "nested" : "sub");
      instead.setf("echo \"%s\" >&7; sleep 0.2; kill -9 $PPID; exit", terminal_says);
      replace_line(pipeline, pattern_line, instead);
      make_fish_script_piped(d, d.sub("fish-root"), pipeline, script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid, id;
      open_mock_verified(f, "fish", sid);
      ScanRun r;
      const char *pattern = nested ? "sub/*/*.tmp" : "sub/*.tmp";
      if(op == 0)
         r.op = run_glob(f, sid, pattern, id);
      else if(op == 1)
         r.op = run_list(f, sid, list_params(nested ? "sub/nested" : "sub"), id);
      else if(op == 2)
         s_rm(f, sid, r, pattern, true, false);
      else if(op == 3)
         s_mmv(f, sid, r, pattern, "dest");
      else if(op == 4)
         s_rm(f, sid, r, "sub", false, true);
      else
         s_chmod(f, sid, r, "sub", "750");
      xstring not_found;
      not_found.setf(" %d\n", static_cast<int>(LFTP_API_ERR_NOT_FOUND));
      struct stat inner, outer;
      const bool inner_kept = lstat(d.sub("fish-root/sub/nested/g.tmp"), &inner) == 0 && (inner.st_mode & 0777) == 0600;
      const bool outer_kept = lstat(d.sub("fish-root/sub/f.tmp"), &outer) == 0 && (outer.st_mode & 0777) == 0600;
      // A read that failed below its first directory ends DONE and names what it lacks.
      bool told = r.op.state == LFTP_API_FS_FAILED && r.op.error_code == LFTP_API_ERR_REMOTE_PROTOCOL;
      if(nested && op == 0) {
         xarray_p<ApiFsItemError> &list = error_scratch();
         assert(f.fs.GetItemErrors(id, list).ok());
         told = r.op.state == LFTP_API_FS_DONE && r.op.items_failed == 1 && list.count() == 1
                && list[0]->code == LFTP_API_ERR_REMOTE_PROTOCOL && !strcmp(S(list[0]->path), "sub/nested");
      }
      const bool ok = r.st.ok() && told && !(r.errors.get() && strstr(r.errors, not_found)) && inner_kept
                      && (nested || (outer_kept && r.op.items_ok == 0));
      if(!ok) {
         (void)fprintf(stderr, "drop at the %s cd, %s: state %d code %d entries %ld kept %d %d\n",
                       nested ? "nested" : "first", ops[op], static_cast<int>(r.op.state),
                       static_cast<int>(r.op.error_code), r.op.entry_count, outer_kept, inner_kept);
         show_run(r);
      }
      CHECK(ok);
      close_session(f, sid);
   }
   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:reconnect-interval-base", 0, static_cast<const char *>(0));
}

// The same for a single change and for cat. Each sends one "cd" into `sub`: before the
// look at the file (rm, chmod), before the change itself (rmdir), or before the read (cat).
static void test_fish_dropped_cd_of_one_path()
{
   static const char *const ops[] = { "rm", "rmdir", "chmod", "cat" };
   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:reconnect-interval-base", 0, "1");
   for(int op = 0; op < 4; op++) {
      Dirs d;
      assert(mkdir(d.sub("fish-root"), 0700) == 0);
      assert(mkdir(d.sub("fish-root/sub"), 0700) == 0);
      assert(mkdir(d.sub("fish-root/sub/empty"), 0700) == 0);
      write_file(d.sub("fish-root/sub/f"), "x");
      assert(chmod(d.sub("fish-root/sub/f"), 0600) == 0);
      xstring mark, script, pipeline, instead;
      mark.set(d.sub("dropped"));
      instead.setf(": >\"%s\"; echo \"%s\" >&7; sleep 0.2; kill -9 $PPID; exit", mark.get(), terminal_says);
      replace_line(pipeline, "'cd '*'sub; echo'*", instead);
      make_fish_script_piped(d, d.sub("fish-root"), pipeline, script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid, id;
      open_mock_verified(f, "fish", sid);
      MutCall c;
      if(op == 0)
         c = m_rm(f, sid, "sub/f");
      else if(op == 1)
         c = m_rmdir(f, sid, "sub/empty");
      else if(op == 2)
         c = m_chmod(f, sid, "sub/f", "750");
      else {
         c.ran = true;
         c.op = run_cat(f, sid, cat_params("sub/f"), id);
      }
      struct stat st;
      const bool kept = lstat(d.sub("fish-root/sub/f"), &st) == 0 && (st.st_mode & 0777) == 0600
                        && lstat(d.sub("fish-root/sub/empty"), &st) == 0;
      const bool ok = access(mark, F_OK) == 0 && c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL) && kept
                      && c.op.byte_count == 0;
      if(!ok) {
         (void)fprintf(stderr, "drop at the cd of %s: kept %d\n", ops[op], kept);
         show_call(ops[op], c);
      }
      CHECK(ok);
      close_session(f, sid);
   }
   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:reconnect-interval-base", 0, static_cast<const char *>(0));
}

// A directory that is not there is still not there: its "cd" is answered.
static void test_fish_missing_directory()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   write_file(d.sub("fish-root/a.tmp"), "a");
   xstring script;
   make_fish_script(d, d.sub("fish-root"), script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "fish", sid);
   ApiFsOperation done = run_glob(f, sid, "nope/*.tmp", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 0 && done.items_failed == 0);
   done = run_glob(f, sid, "nope", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 0 && done.items_failed == 0);
   done = run_list(f, sid, list_params("nope"), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
   done = run_find(f, sid, "nope", id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
   ScanRun r;
   s_rm(f, sid, r, "nope/*.tmp", true, false);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_mmv(f, sid, r, "nope/*.tmp", ".");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_rm(f, sid, r, "nope", false, true);
   CHECK_RUN(r, r.op.state == LFTP_API_FS_FAILED && r.op.error_code == LFTP_API_ERR_NOT_FOUND);
   s_chmod(f, sid, r, "nope", "750");
   CHECK_RUN(r, r.op.state == LFTP_API_FS_FAILED && r.op.error_code == LFTP_API_ERR_NOT_FOUND);
   close_session(f, sid);
}

// The error that a listing of the session's directory ends with.
static int listing_error(RemoteFixture &f, FileAccess *fa)
{
   fa->Open("", FileAccess::LONG_LIST);
   Buffer got;
   int res = FileAccess::DO_AGAIN;
   for(int i = 0; i < PUMP_LIMIT && (res > 0 || res == FileAccess::DO_AGAIN); i++) {
      pump(f);
      res = fa->Read(&got, 4096);
      if(res > 0)
         got.SpaceAdd(res);
   }
   fa->Close();
   return res;
}

// What the session itself reports, with the end marker and, as the command line, without:
// the terminal says something while the listing is read; the shell answers the "cd" before
// the listing with a line and ends; the same for a "cd" of its own.
static void test_fish_dropped_listing_error_codes()
{
   (void)ResMgr::Set("net:max-retries", 0, "1");
   for(int marked = 0; marked < 2; marked++) {
      const int expected = marked ? FileAccess::FATAL : FileAccess::NO_FILE;
      for(int at_cd = 0; at_cd < 3; at_cd++) {
         Dirs d;
         assert(mkdir(d.sub("fish-root"), 0700) == 0);
         assert(mkdir(d.sub("fish-root/sub"), 0700) == 0);
         xstring script, pipeline;
         if(at_cd) {
            replace_line(pipeline, "'cd '*'sub; echo'*", "echo gone; kill -9 $PPID; exit");
            make_fish_script_piped(d, d.sub("fish-root"), pipeline, script);
         } else {
            make_fish_script_with_ls(d, d.sub("fish-root"), "#!/bin/sh\nkill -9 $PPID\n", script);
            quiet_fish_script(d, terminal_says, script);
         }
         set_fish_program(script);
         RemoteFixture f;
         SMTaskRef<FileAccess> fa(FileAccess::New("fish", "mockdroppedhost"));
         CHECK(fa.get() != 0);
         if(marked)
            fa->MarkListEnd();
         if(at_cd)
            fa->Chdir("sub", at_cd == 2);
         int res = FileAccess::IN_PROGRESS;
         if(at_cd == 2) {
            for(int i = 0; i < PUMP_LIMIT && res == FileAccess::IN_PROGRESS; i++) {
               pump(f);
               res = fa->Done();
            }
            fa->Close();
         } else {
            res = listing_error(f, fa.get_non_const());
         }
         if(res != expected)
            (void)fprintf(stderr, "marked %d, at cd %d: %d\n", marked, at_cd, res);
         CHECK(res == expected);
      }
   }
   (void)ResMgr::Set("net:max-retries", 0, "1");
}

// What stays as it was: a link typed by the client is followed by reads and on the way
// to what is changed; an ordinary tree is removed; a session that the API did not
// open sends the old commands.
static int finish_change(RemoteFixture &f, FileAccess *fa, const char *from, const char *to, FileAccess::open_mode mode)
{
   fa->Open2(from, to, mode);
   int res = FileAccess::IN_PROGRESS;
   for(int i = 0; i < PUMP_LIMIT && res == FileAccess::IN_PROGRESS; i++) {
      pump(f);
      res = fa->Done();
   }
   fa->Close();
   return res;
}

// An index that hides the target, and a server that answers 404 for "name/" and 403 for
// "name": the lookups take it for absent. The MOVE of mv and mmv without overwrite says
// so to the server, which keeps the file. via: 0 direct, 1 through a proxy, 2 hftp.
static void http_hidden_target_case(int via)
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a.txt", "a");
   srv.tree.AddFile("/pub/b.txt", "b");
   srv.tree.AddFile("/pub/c.txt", "c");
   srv.tree.AddFile("/pub/.secret", "keep");
   srv.Hide("/pub/.secret");
   srv.FailBare("/pub/.secret", 403);
   srv.tree.AddFile("/pub/m/x", "x");
   srv.tree.AddFile("/pub/dest/x", "keep");
   srv.Hide("/pub/dest/x");
   srv.FailBare("/pub/dest/x", 403);
   xstring proxy;
   http_url(srv, "", "", proxy);
   if(via == 1)
      assert(ResMgr::Set("http:proxy", 0, proxy) == 0);
   if(via == 2) {
      assert(ResMgr::Set("hftp:proxy", 0, proxy) == 0);
      assert(ResMgr::Set("hftp:use-type", 0, "no") == 0);
   }
   {
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid;
      if(via == 0)
         http_url(srv, "", "/pub/", url);
      else
         url.set(via == 1 ? "http://example.test/pub/" : "hftp://example.test/pub/");
      open_session(f, url, sid);

      MutCall c = m_mv(f, sid, "a.txt", ".secret");
      CHECK_CALL("mv onto a hidden file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      CHECK(strstr(S(c.op.error_message), "exists") != 0);
      CHECK(srv.Saw("MOVE ") && srv.Saw("\r\nOverwrite: F\r\n"));
      CHECK(srv.tree.Has("/pub/a.txt") && !strcmp(srv.tree.Find("/pub/.secret")->content.get(), "keep"));

      ScanRun r;
      s_mmv(f, sid, r, "m/x*", "dest");
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_CONFLICT, 0, 1));
      CHECK(has_error(r, "m/x", LFTP_API_ERR_CONFLICT));
      CHECK(srv.tree.Has("/pub/m/x") && !strcmp(srv.tree.Find("/pub/dest/x")->content.get(), "keep"));

      // another refusal of the MOVE is not "exists"
      c = m_mv(f, sid, "missing", "fresh");
      CHECK_CALL("mv of nothing", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));

      // and with a name that is not there the same call goes through
      c = m_mv(f, sid, "c.txt", "fresh");
      CHECK_CALL("mv to a fresh name", c, c.done());
      CHECK(srv.tree.Has("/pub/fresh"));

      // The move is done, its answer is lost, and core sends it again: "exists" is then the
      // moved file, and the message says so.
      srv.tree.AddFile("/pub/d.txt", "d");
      const int sent = srv.Count("MOVE ");
      srv.LoseNextMoveAnswer();
      assert(ResMgr::Set("net:max-retries", 0, "3") == 0);
      assert(ResMgr::Set("net:reconnect-interval-base", 0, "0") == 0);
      c = m_mv(f, sid, "d.txt", "fresh2");
      assert(ResMgr::Set("net:max-retries", 0, "1") == 0);
      assert(ResMgr::Set("net:reconnect-interval-base", 0, "15") == 0);
      CHECK_CALL("mv with a lost answer", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      CHECK(strstr(S(c.op.error_message), "look at the source") != 0);
      CHECK(srv.Count("MOVE ") == sent + 2 && srv.tree.Has("/pub/fresh2") && !srv.tree.Has("/pub/d.txt"));

      // with overwrite the MOVE says nothing: the server's default replaces
      const int refusing = srv.Count("\r\nOverwrite: ");
      const int moves = srv.Count("MOVE ");
      c = m_mv(f, sid, "a.txt", "b.txt", true);
      CHECK_CALL("mv overwrite", c, c.done());
      s_mmv(f, sid, r, "m/x*", "dest", true);
      CHECK_RUN(r, run_done(r, 1));
      CHECK(srv.Count("MOVE ") == moves + 2 && srv.Count("\r\nOverwrite: ") == refusing);
      CHECK(!strcmp(srv.tree.Find("/pub/b.txt")->content.get(), "a"));
      close_session(f, sid);
   }
   assert(ResMgr::Set("http:proxy", 0, "") == 0);
   assert(ResMgr::Set("hftp:proxy", 0, "") == 0);
   assert(ResMgr::Set("hftp:use-type", 0, "yes") == 0);
}

static void test_http_mv_hidden_target()
{
   for(int via = 0; via < 3; via++)
      http_hidden_target_case(via);
}

// The last MOVE that the server got, request line and headers.
static void last_move(const MockHttpServer &srv, xstring &out)
{
   const char *at = 0;
   for(const char *p = srv.log.get(); p && (p = strstr(p, "MOVE ")) != 0; p++)
      at = p;
   CHECK(at != 0);
   const char *end = at ? strstr(at, "\r\n\r\n") : 0;
   CHECK(end != 0);
   if(end)
      out.nset(at, static_cast<int>(end - at) + 4);
}

// The command line never guards a target: the MOVE of its sessions has the bytes it
// always had, and a guarded one differs by the one header. via: as above.
static void http_move_bytes_case(int via)
{
   MockHttpServer srv;
   xstring proxy, port;
   http_url(srv, "", "", proxy);
   port.setf("%d", srv.Port());
   if(via == 1)
      assert(ResMgr::Set("http:proxy", 0, proxy) == 0);
   if(via == 2) {
      assert(ResMgr::Set("hftp:proxy", 0, proxy) == 0);
      assert(ResMgr::Set("hftp:use-type", 0, "no") == 0);
   }
   {
      RemoteFixture f;
      f.servers.http = &srv;
      SMTaskRef<FileAccess> fa(via == 0 ? FileAccess::New("http", "127.0.0.1", port)
                                        : FileAccess::New(via == 1 ? "http" : "hftp", "example.test"));
      CHECK(fa.get() != 0);
      CHECK(fa->TargetGuard() == FileAccess::GUARD_NONE);
      static const FileAccess::target_guard_t guards[] =
         { FileAccess::GUARD_NONE, FileAccess::GUARD_PLAIN_FILE, FileAccess::GUARD_ABSENT };
      xstring sent[3];
      for(int i = 0; i < 3; i++) {
         srv.tree.AddFile("/pub/from", "x");
         fa->GuardTarget(guards[i]);
         CHECK(finish_change(f, fa.get_non_const(), "/pub/from", "/pub/to", FileAccess::RENAME) == FileAccess::OK);
         last_move(srv, sent[i]);
         srv.tree.Remove("/pub/to");
      }
      CHECK(sent[0].length() > 0 && !strstr(sent[0].get(), "Overwrite"));
      CHECK(!strcmp(sent[1].get(), sent[0].get()));
      const char *header = strstr(sent[2].get(), "Overwrite: F\r\n");
      CHECK(header != 0);
      if(header) {
         xstring rest;
         rest.nset(sent[2].get(), static_cast<int>(header - sent[2].get()));
         rest.append(header + strlen("Overwrite: F\r\n"));
         CHECK(!strcmp(rest.get(), sent[0].get()));
      }
   }
   assert(ResMgr::Set("http:proxy", 0, "") == 0);
   assert(ResMgr::Set("hftp:proxy", 0, "") == 0);
   assert(ResMgr::Set("hftp:use-type", 0, "yes") == 0);
}

static void test_http_move_bytes()
{
   for(int via = 0; via < 3; via++)
      http_move_bytes_case(via);
}

static void finish_list(RemoteFixture &f, ListInfo *li)
{
   for(int i = 0; i < PUMP_LIMIT && !li->Done(); i++)
      pump(f);
   CHECK(li->Done());
}

static bool is_fifo(const char *path);

static void test_fish_guard_controls()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   assert(mkdir(d.sub("fish-root/real"), 0700) == 0);
   assert(mkdir(d.sub("fish-root/real/sub"), 0700) == 0);
   write_file(d.sub("fish-root/real/sub/f"), "f");
   write_file(d.sub("fish-root/real/x1"), "x");
   write_file(d.sub("fish-root/real/y"), "y");
   assert(symlink("real", d.sub("fish-root/dl")) == 0);
   xstring log_path, pipeline, script;
   log_path.set(d.sub("commands.log"));
   pipeline.setf("tee -a '%s' | /bin/sh", log_path.get());
   make_fish_script_piped(d, d.sub("fish-root"), pipeline, script);
   set_fish_program(script);
   struct stat st;
   xstring text;
   {
      RemoteFixture f;
      xstring sid, id, op_id;
      open_mock_verified(f, "fish", sid);
      ApiFsOperation done = run_list(f, sid, list_params("dl"), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 3);
      ApiFsOperation walked = run_find(f, sid, "dl", op_id);
      CHECK(walked.state == LFTP_API_FS_DONE && walked.items_failed == 0);
      read_text(log_path, text);
      CHECK(!strstr(text.get(), "[ -h "));   // a read asks nothing about links
      CHECK(strstr(text.get(), "ls -la ; echo '### 200 ") != 0);

      MutCall c = m_chmod(f, sid, "dl/y", "640");
      CHECK_CALL("chmod below a link", c, c.done());
      CHECK(stat(d.sub("fish-root/real/y"), &st) == 0 && (st.st_mode & 07777) == 0640);
      ScanRun r;
      s_rm(f, sid, r, "dl/x*", true, false);
      CHECK_RUN(r, run_done(r, 1));
      CHECK(lstat(d.sub("fish-root/real/x1"), &st) != 0);
      s_rm(f, sid, r, "dl/sub", false, true);
      CHECK_RUN(r, run_done(r, 2));
      CHECK(lstat(d.sub("fish-root/real/sub"), &st) != 0);
      s_rm(f, sid, r, "real", false, true);
      CHECK_RUN(r, run_done(r, 2));
      CHECK(lstat(d.sub("fish-root/real"), &st) != 0);
      close_session(f, sid);
   }
   read_text(log_path, text);
   (void)fprintf(stderr, "commands of the API session:\n%s\n", text.get());

   // the command line's session, with fish:use-list-marker on and then off
   assert(mkdir(d.sub("fish-root/cli"), 0700) == 0);
   write_file(d.sub("fish-root/cli/f"), "f");
   write_file(d.sub("fish-root/cli/g"), "g");
   assert(mkfifo(d.sub("fish-root/cli/p"), 0644) == 0);
   assert(mkdir(d.sub("fish-root/cli/dir"), 0700) == 0);
   assert(symlink("dir", d.sub("fish-root/cli/ld")) == 0);
   for(int off = 0; off < 2; off++) {
      if(off) {
         (void)ResMgr::Set("fish:use-list-marker", 0, "no");
         write_file(d.sub("fish-root/cli/g"), "g");
         assert(unlink(d.sub("fish-root/cli/g2")) == 0 && unlink(d.sub("fish-root/cli/h")) == 0);
         assert(unlink(d.sub("fish-root/cli/s")) == 0);
         // a connection of the first pass may be used again, and writes on there
         assert(truncate(log_path, 0) == 0);
      } else {
         assert(unlink(log_path) == 0);
      }
      {
         RemoteFixture f;
         SMTaskRef<FileAccess> fa(FileAccess::New("fish", "mockclihost"));
         CHECK(fa.get() != 0);
         fa->Open("cli", FileAccess::LONG_LIST);
         Buffer got;
         int res = -1;
         long total = 0;
         for(int i = 0; i < PUMP_LIMIT && res != 0; i++) {
            pump(f);
            res = fa->Read(&got, 4096);
            CHECK(res >= 0 || res == FileAccess::DO_AGAIN);
            if(res > 0)
               total += res;
         }
         CHECK(res == 0 && total > 0);
         fa->Close();
         fa->Chmod("cli/f", 0640);
         res = FileAccess::IN_PROGRESS;
         for(int i = 0; i < PUMP_LIMIT && res == FileAccess::IN_PROGRESS; i++) {
            pump(f);
            res = fa->Done();
         }
         CHECK(res == FileAccess::OK);
         fa->Close();
         // rename and link
         CHECK(finish_change(f, fa.get_non_const(), "cli/g", "cli/g2", FileAccess::RENAME) == FileAccess::OK);
         CHECK(finish_change(f, fa.get_non_const(), "cli/g2", "cli/h", FileAccess::LINK) == FileAccess::OK);
         CHECK(finish_change(f, fa.get_non_const(), "g2", "cli/s", FileAccess::SYMLINK) == FileAccess::OK);
         // the command line's look at a listing: the FIFO is not in it
         FileAccessRef ref(FileAccess::New("fish", "mockclihost"));
         GetFileInfo *plain = new GetFileInfo(ref, "cli", false);
         plain->DontPrependPath();
         SMTaskRef<ListInfo> all(plain);
         finish_list(f, all.get_non_const());
         CHECK(!all->Error());
         Ref<FileSet> files(all.Cast<GetFileInfo>()->GetResult());
         CHECK(files.get() && files->FindByName("f") && !files->FindByName("p"));
         all.unset();
         SMTaskRef<ListInfo> one(new GetFileInfo(ref, "cli/p", true));
         finish_list(f, one.get_non_const());
         CHECK(one->Error());
      }
      read_text(log_path, text);
      const char *list_line = "#LIST cli\nls -la cli; echo '### 200";
      const char *sent = strstr(text.get(), list_line);
      CHECK(sent != 0);
      if(sent && !off) {   // marked, as the API's: a token of 32 hex digits
         sent += strlen(list_line);
         CHECK(sent[0] == ' ' && strspn(sent + 1, "0123456789abcdef") == 32 && !strncmp(sent + 33, "'\n", 2));
      } else if(sent) {
         CHECK(!strncmp(sent + strlen(list_line), "'\n", 2));
      }
      CHECK(strstr(text.get(), "#CHMOD 0640 cli/f\nchmod 0640 cli/f; echo '### 000'\n") != 0);
      CHECK(strstr(text.get(), "#RENAME cli/g cli/g2\nmv cli/g cli/g2; echo '### 000'\n") != 0);
      CHECK(strstr(text.get(), "#LINK cli/g2 cli/h\nln cli/g2 cli/h; echo '### 000'\n") != 0);
      CHECK(strstr(text.get(), "#SYMLINK g2 cli/s\nln -s g2 cli/s; echo '### 000'\n") != 0);
      CHECK(!strstr(text.get(), "[ -h ") && !strstr(text.get(), "if "));
   }
   (void)ResMgr::Set("fish:use-list-marker", 0, static_cast<const char *>(0));

   // a guarded session: a "/" at the end of the target does not pass the guard
   assert(unlink(log_path) == 0);
   {
      RemoteFixture f;
      SMTaskRef<FileAccess> fa(FileAccess::New("fish", "mockguardhost"));
      CHECK(fa.get() != 0);
      fa->GuardTarget(FileAccess::GUARD_PLAIN_FILE);
      static const char *const refused[] = { "cli/dir", "cli/dir/", "cli/ld//", "cli/p/" };
      for(size_t i = 0; i < 4; i++)
         CHECK(finish_change(f, fa.get_non_const(), "cli/f", refused[i], FileAccess::RENAME) == FileAccess::NO_ACCESS);
      CHECK(finish_change(f, fa.get_non_const(), "cli/f", "cli/h", FileAccess::RENAME) == FileAccess::OK);
      fa->GuardTarget(FileAccess::GUARD_ABSENT);
      static const char *const taken[] = { "cli/h", "cli/h/", "cli/ld/", "cli/p" };
      for(size_t i = 0; i < 4; i++)
         CHECK(finish_change(f, fa.get_non_const(), "cli/g2", taken[i], FileAccess::SYMLINK) == FileAccess::NO_ACCESS);
      SMTaskRef<FileAccess> clone(fa->Clone());
      CHECK(clone->TargetGuard() == FileAccess::GUARD_ABSENT);
   }
   CHECK(lstat(d.sub("fish-root/cli/h"), &st) == 0 && S_ISREG(st.st_mode));
   CHECK(lstat(d.sub("fish-root/cli/dir/f"), &st) != 0 && lstat(d.sub("fish-root/cli/dir/g2"), &st) != 0);
   CHECK(is_fifo(d.sub("fish-root/cli/p")));
   read_text(log_path, text);
   CHECK(strstr(text.get(), "if [ -h cli/ld ] || { [ -e cli/ld ] && [ ! -f cli/ld ]; }; then echo '") != 0);
   CHECK(strstr(text.get(), "else mv cli/f cli/ld//; fi; echo '### 000'\n") != 0);
   CHECK(strstr(text.get(), "if [ -e cli/h ] || [ -h cli/h ]; then echo '") != 0);
}

// Reads a whole listing of the session's directory into `text`.
static void read_listing(RemoteFixture &f, FileAccess *fa, xstring &text)
{
   fa->Open("", FileAccess::LONG_LIST);
   Buffer got;
   text.set("");
   int res = -1;
   for(int i = 0; i < PUMP_LIMIT && res != 0; i++) {
      pump(f);
      res = fa->Read(&got, 4096);
      CHECK(res >= 0 || res == FileAccess::DO_AGAIN);
      if(res > 0) {
         got.SpaceAdd(res);
         const char *b;
         int len;
         got.Get(&b, &len);
         text.append(b, len);
         got.Skip(len);
      }
   }
   CHECK(res == 0);
   fa->Close();
}

// A listing with a marker of its own is sent only when no reply is owed any more:
// here one is, of a chmod that was given up.
static void test_fish_marked_listing_waits()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   write_file(d.sub("fish-root/a"), "a");
   xstring script, chmod_path;
   make_fish_script_with_ls(d, d.sub("fish-root"), "#!/bin/sh\nexec /bin/ls \"$@\"\n", script);
   chmod_path.set(d.sub("fake-bin/chmod"));
   write_file(chmod_path, "#!/bin/sh\nsleep 1\nexec /bin/chmod \"$@\"\n");
   assert(chmod(chmod_path, 0700) == 0);
   set_fish_program(script);
   RemoteFixture f;
   SMTaskRef<FileAccess> fa(FileAccess::New("fish", "mockmarkedhost"));
   CHECK(fa.get() != 0);
   fa->MarkListEnd();
   xstring text;
   read_listing(f, fa.get_non_const(), text);
   CHECK(strstr(text.get(), " a\n") != 0);
   fa->Chmod("a", 0640);
   for(int i = 0; i < 300; i++) {
      pump(f);
      CHECK(fa->Done() == FileAccess::IN_PROGRESS);
   }
   fa->Close();
   read_listing(f, fa.get_non_const(), text);
   CHECK(strstr(text.get(), " a\n") != 0 && !strstr(text.get(), "###"));
   fa->Chmod("a", 0600);
   int res = FileAccess::IN_PROGRESS;
   for(int i = 0; i < PUMP_LIMIT && res == FileAccess::IN_PROGRESS; i++) {
      pump(f);
      res = fa->Done();
   }
   CHECK(res == FileAccess::OK);
   fa->Close();
}

// The listing parsers keep FIFOs, sockets, devices and doors beside the files: the
// set as the command line reads it holds none of them.
static void check_beside(const FileSet &set, const char *const *names, size_t n)
{
   const FileSet *other = set.GetSpecial();
   CHECK(other && other->count() == static_cast<int>(n));
   for(size_t i = 0; i < n; i++) {
      const FileInfo *fi = set.FindSpecial(names[i]);
      if(!fi)
         (void)fprintf(stderr, "no special entry %s\n", names[i]);
      CHECK(fi && fi->special && !fi->Has(FileInfo::TYPE) && !fi->Has(FileInfo::SIZE) && fi->Has(FileInfo::MODE));
      CHECK(!set.FindByName(names[i]));
   }
}

static void test_special_lines_stay_beside()
{
   static const char lines[] =
      "prw-r--r--  1 u g 0 Jan  1  2020 pipe\n"
      "srwxr-xr-x. 1 u g 0 Jan  1 10:00 sock\n"
      "crw-rw----  1 root disk 8,   0 Jan  1  2020 sda\n"
      "brw-rw----+ 1 root 259, 1 Jan  1 10:00 nv me\n"
      "Drw-r--r--  1 u g 0 Jan  1  2020 door\n"
      "-rw-r--r--  1 u g 5 Jan  1  2020 a.txt\n"
      "sh: 1: ls: not found\n"
      "prw-r--r--  1 u g 0 Jan  1  2020 a/b\n";
   static const char *const names[] = { "door", "nv me", "pipe", "sda", "sock" };
   static const char *const protos[] = { "fish", "ftp" };
   for(size_t p = 0; p < 2; p++) {
      SMTaskRef<FileAccess> fa(FileAccess::New(protos[p], "mocklineshost"));
      CHECK(fa.get() != 0);
      int err = 0;
      Ref<FileSet> set(fa->ParseLongList(lines, static_cast<int>(strlen(lines)), &err));
      CHECK(set.get() && set->count() == 1 && set->FindByName("a.txt"));
      check_beside(*set, names, 5);
      CHECK(!strcmp(set->FindSpecial("sda")->group, "disk"));
      CHECK(!set->FindSpecial("nv me")->Has(FileInfo::GROUP));
      FileSet copy(set.get());
      check_beside(copy, names, 5);
      FileSet merged;
      merged.Merge(set.get());
      check_beside(merged, names, 5);
      FileSet inserted;
      inserted.Add(new FileInfo("z"));
      inserted.Merge_insert(set.get());
      check_beside(inserted, names, 5);
      copy.PrependPath("d");
      CHECK(copy.FindSpecial("d/pipe") && !copy.FindSpecial("pipe"));
      copy.Empty();
      CHECK(!copy.GetSpecial() && copy.count() == 0);
   }
   static const char mlsd[] =
      "type=file;size=5; a.txt\r\n"
      "type=OS.unix=fifo;modify=20200101000000;UNIX.mode=0644; pipe\r\n"
      "type=OS.unix=chr-4/1;modify=20200101000000;UNIX.mode=0600; tty\r\n";
   static const char *const mlsd_names[] = { "pipe", "tty" };
   SMTaskRef<FileAccess> fa(FileAccess::New("ftp", "mocklineshost"));
   int err = 0;
   Ref<FileSet> set(fa->ParseLongList(mlsd, static_cast<int>(strlen(mlsd)), &err));
   CHECK(set.get() && set->count() == 1);
   check_beside(*set, mlsd_names, 2);
   CHECK(err > 0);   // as before: the command line also asks for a LIST
}

// Lines of an `ls` listing that are read as entries: a name that is there twice as
// two kinds of thing is marked, and the mark survives a copy and a merge; two
// listings that differ about a name mark nothing.
// ---------------------------------------------------------------------------
// FIFOs, sockets and devices on remote sessions
// ---------------------------------------------------------------------------

// The entry named `name` is there and is OTHER, without a size.
static bool is_other(xarray_p<ApiFsEntry> &list, const char *name)
{
   const ApiFsEntry *e = find_entry(list, name);
   const bool ok = e && e->type == LFTP_API_FS_TYPE_OTHER && !e->has_size && e->operable;
   if(!ok)
      (void)fprintf(stderr, "entry %s: %s, type %d\n", name, e ? "listed" : "not listed",
                    e ? static_cast<int>(e->type) : -1);
   return ok;
}

static bool path_is_other(xarray_p<ApiFsEntry> &list, const char *path)
{
   for(int i = 0; i < list.count(); i++) {
      if(!strcmp(S(list[i]->path), path))
         return list[i]->type == LFTP_API_FS_TYPE_OTHER && !list[i]->has_size;
   }
   (void)fprintf(stderr, "no path %s\n", path);
   return false;
}

// The session's directory holds a.txt, the FIFO `pipe`, the socket `s.sock`, the
// directory dest with a FIFO dest/a.txt, and tree/ with the file f, the FIFO p and
// the socket q.sock. Every protocol is asked the same.
static void check_special_reads(RemoteFixture &f, const char *sid)
{
   xstring id;
   // twice: the second listing may come from the cache
   for(int i = 0; i < 3; i++) {
      ApiFsOperation done = run_list(f, sid, list_params(0, false, i == 2), id);
      CHECK(done.state == LFTP_API_FS_DONE && done.items_failed == 0);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      CHECK(is_other(list, "pipe"));
      CHECK(is_other(list, "s.sock"));
      CHECK(find_entry(list, "a.txt")->type == LFTP_API_FS_TYPE_FILE);
   }
   ApiFsOperation done = run_list(f, sid, list_params("pipe"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   CHECK(is_other(fetch_entries(f, id), "pipe"));
   done = run_list(f, sid, list_params("tree/p", true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   CHECK(fetch_entries(f, id)[0]->type == LFTP_API_FS_TYPE_OTHER);
   done = run_find(f, sid, "tree", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.items_failed == 0);
   xarray_p<ApiFsEntry> &found = fetch_entries(f, id);
   CHECK(path_is_other(found, "tree/p"));
   CHECK(path_is_other(found, "tree/q.sock"));
   done = run_glob(f, sid, "*.sock", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   CHECK(path_is_other(fetch_entries(f, id), "s.sock"));
   done = run_glob(f, sid, "tree/*", id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 3);
   CHECK(path_is_other(fetch_entries(f, id), "tree/p"));

   lftp_api_fs_du_params_t du;
   memset(&du, 0, sizeof(du));
   du.path = "tree";
   du.all_files = 1;
   ApiFsOperation started;
   ApiStatus st = f.fs.StartDu(sid, du, &started);
   done = wait_started(f, st, started, LFTP_API_FS_DU, id);
   CHECK(done.state == LFTP_API_FS_DONE && done.items_failed == 0);
   xarray_p<ApiFsEntry> &sizes = fetch_entries(f, id);
   int special = 0;
   for(int i = 0; i < sizes.count(); i++) {
      if(!strcmp(S(sizes[i]->path), "tree/p") || !strcmp(S(sizes[i]->path), "tree/q.sock")) {
         CHECK(sizes[i]->size == 0);
         special++;
      }
   }
   CHECK(special == 2);
}

// Still a FIFO or a socket for a fresh listing.
static void check_still_other(RemoteFixture &f, const char *sid, const char *dir, const char *name)
{
   xstring id;
   ApiFsOperation done = run_list(f, sid, list_params(dir, false, true), id);
   CHECK(done.state == LFTP_API_FS_DONE);
   CHECK(is_other(fetch_entries(f, id), name));
}

static void check_gone(RemoteFixture &f, const char *sid, const char *dir, const char *name)
{
   xstring id;
   ApiFsOperation done = run_list(f, sid, list_params(dir, false, true), id);
   CHECK(done.state == LFTP_API_FS_DONE);
   CHECK(!find_entry(fetch_entries(f, id), name));
}

// Nothing replaces one of them, with overwrite or without.
static void check_special_targets(RemoteFixture &f, const char *sid)
{
   static const char *const targets[] = { "pipe", "s.sock" };
   for(size_t i = 0; i < 2; i++) {
      for(int overwrite = 0; overwrite < 2; overwrite++) {
         MutCall c = m_mv(f, sid, "a.txt", targets[i], overwrite != 0);
         CHECK_CALL("mv onto a special file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      }
      MutCall c = m_ln(f, sid, "a.txt", targets[i], true);
      CHECK_CALL("ln -s onto a special file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      c = m_ln(f, sid, "a.txt", targets[i], false);
      CHECK_CALL("ln onto a special file", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      check_still_other(f, sid, 0, targets[i]);
   }
   ScanRun r;
   s_mmv(f, sid, r, "a.txt", "dest", true);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_CONFLICT, 0, 1));
   check_still_other(f, sid, "dest", "a.txt");
}

// In a change one of them is a leaf, like a file.
static void check_special_changes(RemoteFixture &f, const char *sid)
{
   xstring id;
   MutCall c = m_chmod(f, sid, "pipe", "600");
   CHECK_CALL("chmod of a FIFO", c, c.done());
   ApiFsOperation done = run_list(f, sid, list_params("pipe", false, true), id);
   CHECK(done.state == LFTP_API_FS_DONE && fetch_entries(f, id)[0]->mode == 0600);
   ScanRun r;
   s_chmod(f, sid, r, "tree", "750");
   CHECK_RUN(r, run_done(r, 4));
   done = run_list(f, sid, list_params("tree", false, true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 3);
   CHECK(find_entry(fetch_entries(f, id), "p")->mode == 0750);
   // a socket that a pattern matches
   s_rm(f, sid, r, "*.sock", true, false);
   CHECK_RUN(r, run_done(r, 1));
   check_gone(f, sid, 0, "s.sock");
   s_mmv(f, sid, r, "tree/q.so*", "dest");
   CHECK_RUN(r, run_done(r, 1));
   check_still_other(f, sid, "dest", "q.sock");
   s_rm(f, sid, r, "tree", false, true);
   CHECK_RUN(r, run_done(r, 3));
   check_gone(f, sid, 0, "tree");
   c = m_mv(f, sid, "pipe", "pipe2");
   CHECK_CALL("mv of a FIFO", c, c.done());
   check_still_other(f, sid, 0, "pipe2");
   c = m_rm(f, sid, "pipe2");
   CHECK_CALL("rm of a FIFO", c, c.done());
   check_gone(f, sid, 0, "pipe2");
}

static void make_socket(const char *path)
{
   assert(mknod(path, S_IFSOCK | 0600, 0) == 0);
}

static void fish_special_tree(const Dirs &d)
{
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   write_file(d.sub("fish-root/a.txt"), "hello");
   assert(mkfifo(d.sub("fish-root/pipe"), 0644) == 0);
   make_socket(d.sub("fish-root/s.sock"));
   assert(mkdir(d.sub("fish-root/dest"), 0700) == 0);
   assert(mkfifo(d.sub("fish-root/dest/a.txt"), 0644) == 0);
   assert(mkdir(d.sub("fish-root/tree"), 0700) == 0);
   write_file(d.sub("fish-root/tree/f"), "1");
   assert(mkfifo(d.sub("fish-root/tree/p"), 0644) == 0);
   make_socket(d.sub("fish-root/tree/q.sock"));
}

static bool is_fifo(const char *path)
{
   struct stat st;
   return lstat(path, &st) == 0 && S_ISFIFO(st.st_mode);
}

// A listing that leaves a FIFO out, while the look-up's `ls -lLd` shows it: the line
// is one for a kind of entry that the parser drops, and it says that the name exists.
static void test_fish_special_reply()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   write_file(d.sub("fish-root/a.txt"), "hello");
   assert(mkfifo(d.sub("fish-root/unlisted"), 0644) == 0);
   xstring script;
   make_fish_script_with_ls(d, d.sub("fish-root"),
      "#!/bin/sh\nif [ \"$1\" = -la ]; then /bin/ls \"$@\" | grep -v ' unlisted$'; else exec /bin/ls \"$@\"; fi\n", script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "fish", sid);
   ApiFsOperation done = run_list(f, sid, list_params("unlisted", true), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   CHECK(fetch_entries(f, id)[0]->type == LFTP_API_FS_TYPE_OTHER);
   done = run_list(f, sid, list_params("nope", true), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
   close_session(f, sid);
}

static void test_fish_special_files()
{
   Dirs d;
   fish_special_tree(d);
   xstring script;
   make_fish_script(d, d.sub("fish-root"), script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "fish", sid);
   check_special_reads(f, sid);
   // a listing from the cache holds them too
   ApiFsOperation done = run_list(f, sid, list_params("dest"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   assert(unlink(d.sub("fish-root/dest/a.txt")) == 0);
   done = run_list(f, sid, list_params("dest"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   CHECK(is_other(fetch_entries(f, id), "a.txt"));
   assert(mkfifo(d.sub("fish-root/dest/a.txt"), 0644) == 0);

   check_special_targets(f, sid);
   CHECK(is_fifo(d.sub("fish-root/pipe")) && file_exists(d.sub("fish-root/a.txt")));
   check_special_changes(f, sid);
   CHECK(!file_exists(d.sub("fish-root/tree")) && !file_exists(d.sub("fish-root/s.sock")));
   close_session(f, sid);
}

static void test_sftp_special_files()
{
   Dirs d;
   set_sftp_program("special", d.sub("sftp.log"));
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "sftp", sid);
   check_special_reads(f, sid);
   // devices
   ApiFsOperation done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE);
   CHECK(is_other(fetch_entries(f, id), "tty"));
   CHECK(is_other(fetch_entries(f, id), "disk"));
   check_special_targets(f, sid);
   xstring log;
   read_text(d.sub("sftp.log"), log);
   CHECK(!strstr(log.get(), "RENAME") && !strstr(log.get(), "SYMLINK"));
   check_special_changes(f, sid);
   close_session(f, sid);
}

static void ftp_special_tree(MockFtpServer &srv)
{
   srv.tree.AddFile("/home/alice/a.txt", "hello");
   srv.tree.AddSpecial("/home/alice/pipe", 'p');
   srv.tree.AddSpecial("/home/alice/s.sock", 's');
   srv.tree.AddDir("/home/alice/dest");
   srv.tree.AddSpecial("/home/alice/dest/a.txt", 'p');
   srv.tree.AddFile("/home/alice/tree/f", "1");
   srv.tree.AddSpecial("/home/alice/tree/p", 'p');
   srv.tree.AddSpecial("/home/alice/tree/q.sock", 's');
}

static void test_ftp_special_files()
{
   MockFtpServer srv;
   ftp_special_tree(srv);
   srv.tree.AddSpecial("/home/alice/tty", 'c');
   RemoteFixture f;
   xstring sid, id;
   open_alice(f, srv, sid);
   check_special_reads(f, sid);
   ApiFsOperation done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE);
   CHECK(is_other(fetch_entries(f, id), "tty"));
   check_special_targets(f, sid);
   CHECK(!srv.Saw("RNFR") && !srv.Saw("SITE SYMLINK") && !srv.Saw("SITE LINK"));
   check_special_changes(f, sid);
   close_session(f, sid);
}

// A name that LIST hides is found by asking about it: the date, and the size for a
// server that has no MDTM. An empty file is there as much as any other.
static void test_ftp_hidden_target_without_mdtm()
{
   MockFtpServer srv;
   srv.no_mdtm = true;
   srv.tree.AddFile("/home/alice/a.txt", "hello");
   srv.tree.AddFile("/home/alice/.full", "x")->hidden = true;
   srv.tree.AddFile("/home/alice/.empty", "")->hidden = true;
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   static const char *const targets[] = { ".full", ".empty" };
   for(size_t i = 0; i < 2; i++) {
      for(int overwrite = 0; overwrite < 2; overwrite++) {
         MutCall c = m_mv(f, sid, "a.txt", targets[i], overwrite != 0);
         CHECK_CALL(targets[i], c, c.failed_with(LFTP_API_ERR_CONFLICT));
      }
      MutCall c = m_ln(f, sid, "a.txt", targets[i], true);
      CHECK_CALL(targets[i], c, c.failed_with(LFTP_API_ERR_CONFLICT));
   }
   CHECK(!srv.Saw("RNFR") && !srv.Saw("SITE SYMLINK"));
   // and what is not there still is not
   MutCall c = m_mv(f, sid, "a.txt", ".other");
   CHECK_CALL("mv to a name that is not there", c, c.done());
   close_session(f, sid);
}

// `mv` into a directory, and `ln` into one, put the entry inside it: the server is
// asked about the target in the same command. Here it appears after the look-up.
static void test_fish_target_appears()
{
   static const char *const late_ls =
      "#!/bin/sh\n/bin/ls \"$@\"\nrc=$?\n"
      "if [ \"$1\" = -lLd ]; then case \"$2\" in\n"
      " *late-dir) mkdir -p late-dir ;;\n"
      " *late-link) ln -sfn precious late-link ;;\n"
      " *late-file) echo new > late-file ;;\n"
      " *late-fifo) mkfifo late-fifo 2>/dev/null ;;\n"
      "esac; fi\nexit $rc\n";
   static const char *const targets[] = { "late-dir", "late-link", "late-file", "late-fifo" };
   // how: 0 mv, 1 mv with overwrite, 2 ln -s, 3 ln
   for(int how = 0; how < 4; how++) {
      for(int t = 0; t < 4; t++) {
         Dirs d;
         assert(mkdir(d.sub("fish-root"), 0700) == 0);
         assert(mkdir(d.sub("fish-root/precious"), 0700) == 0);
         write_file(d.sub("fish-root/f"), "moved");
         xstring script;
         make_fish_script_with_ls(d, d.sub("fish-root"), late_ls, script);
         set_fish_program(script);
         RemoteFixture f;
         xstring sid;
         open_mock_verified(f, "fish", sid);
         MutCall c = how < 2 ? m_mv(f, sid, "f", targets[t], how == 1) : m_ln(f, sid, "f", targets[t], how == 2);
         // a plain file may be replaced with overwrite
         if(how == 1 && t == 2) {
            CHECK_CALL("mv with overwrite onto a file that appears", c, c.done());
            xstring text;
            read_text(d.sub("fish-root/late-file"), text);
            CHECK(!strcmp(text.get(), "moved"));
         } else {
            CHECK_CALL(targets[t], c, c.failed_with(LFTP_API_ERR_CONFLICT));
            CHECK(file_exists(d.sub("fish-root/f")));
            CHECK(!file_exists(d.sub("fish-root/precious/f")) && !file_exists(d.sub("fish-root/late-dir/f")));
         }
         close_session(f, sid);
      }
   }
}

// A forged plain-file line " x" beside the real link " x" to a directory, which this
// `ls` makes lftp read as "x": the look-up and the listing both take " x" for a file.
static void test_fish_forged_target_line()
{
   for(int overwrite = 0; overwrite < 2; overwrite++) {
      Dirs d;
      fish_trap_tree(d);
      add_victim_link(d, " x", "../precious");
      struct timespec old[2];
      memset(old, 0, sizeof(old));
      old[0].tv_sec = old[1].tv_sec = 1577880000;   // 2020: `ls` prints the year
      assert(utimensat(AT_FDCWD, d.sub("fish-root/victim/ x"), old, AT_SYMLINK_NOFOLLOW) == 0);
      add_victim_file(d, "a\n-rwxr-xr-x 2 u g 40 Jan  1 10:00  x");
      write_file(d.sub("fish-root/victim/f"), "moved");
      xstring script;
      make_fish_script_with_ls(d, d.sub("fish-root"), one_space_year_ls, script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "fish", sid);
      MutCall c = m_mv(f, sid, "victim/f", "victim/ x", overwrite != 0);
      CHECK_CALL("mv onto a forged file line", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      CHECK(file_exists(d.sub("fish-root/victim/f")) && !file_exists(d.sub("fish-root/precious/f")));
      close_session(f, sid);
   }
}

// A forged FIFO line beside a real entry of the same name: the listing is ambiguous.
static void test_fish_forged_special_line()
{
   Dirs d;
   fish_trap_tree(d);
   add_victim_file(d, "x");
   add_victim_file(d, "a\nprw-r--r-- 1 u g 0 Jan  1  2020 x");
   xstring script;
   make_fish_script(d, d.sub("fish-root"), script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "fish", sid);
   ScanRun r;
   s_rm(f, sid, r, "victim/x*", true, false);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 1));
   CHECK(file_exists(d.sub("fish-root/victim/x")));
   close_session(f, sid);
}

static void test_listed_duplicates_are_marked()
{
   FileSet one, other;
   FileInfo *fi = new FileInfo("n");
   fi->SetType(FileInfo::NORMAL);
   one.AddListed(fi);
   fi = new FileInfo("n");
   fi->SetType(FileInfo::NORMAL);
   one.AddListed(fi);
   CHECK(one.count() == 1 && !one[0]->ambiguous);
   fi = new FileInfo("n");
   fi->SetType(FileInfo::SYMLINK);
   other.AddListed(fi);
   one.Merge(&other);
   CHECK(!one[0]->ambiguous);
   one.Merge_insert(&other);
   CHECK(!one[0]->ambiguous);
   fi = new FileInfo("n");
   fi->SetType(FileInfo::DIRECTORY);
   one.AddListed(fi);
   CHECK(one.count() == 1 && one[0]->ambiguous);
   FileInfo copy(*one[0]);
   CHECK(copy.ambiguous);
   FileSet merged;
   merged.Add(new FileInfo("n"));
   merged.Merge(&one);
   CHECK(merged[0]->ambiguous);
}

static void ftp_trap_tree(MockFtpServer &srv, const char *link, const char *target, const char *forged,
                          bool link_listed = true)
{
   srv.tree.AddDir("/home/alice/precious", 0700);
   srv.tree.AddFile("/home/alice/precious/keep.txt", "keep", 0600);
   srv.tree.AddFile("/home/alice/victim/real/x", "x");
   srv.tree.AddDir("/home/alice/dest");
   xstring path;
   path.setf("/home/alice/victim/%s", link);
   srv.tree.AddLink(path, target)->hidden = !link_listed;
   srv.tree.AddRaw("/home/alice/victim", forged);
}

// The same over FTP, where only the listing can be judged.
static void test_ftp_forged_listing_line()
{
   // The last one stands for a link whose own line is read as another name: only the
   // forged line has this one.
   static const struct {
      const char *link, *forged;
      bool listed;
   } traps[] = {
      { "link", "a\ndrwxr-xr-x 2 u g 40 Jan  1  2020 link", true },
      { "a -> b", "0\ndrwxr-xr-x 2 u g 40 Jan  1  2020 a -> b", true },
      { " link", "a\ndrwxr-xr-x 2 u g 40 Jan  1  2020  link", true },
      { " link", "a\ndrwxr-xr-x 2 u g 40 Jan  1  2020  link", false },
   };
   for(int t = 0; t < 4; t++) {
      for(int op = 0; op < TRAP_OPS; op++) {
         MockFtpServer srv;
         ftp_trap_tree(srv, traps[t].link, "../precious", traps[t].forged, traps[t].listed);
         RemoteFixture f;
         xstring sid;
         open_alice(f, srv, sid);
         ScanRun r;
         run_trap(f, sid, r, op);
         xstring link_path;
         link_path.setf("victim/%s", traps[t].link);
         const bool ok = r.st.ok() && r.op.state == LFTP_API_FS_FAILED && r.op.items_failed >= 1
                         && has_error(r, link_path, LFTP_API_ERR_REMOTE_PROTOCOL) && !srv.Saw("keep.txt")
                         && exists_in(srv, "/home/alice/precious/keep.txt");
         if(!ok) {
            (void)fprintf(stderr, "trap %d, operation %d\n", t, op);
            show_run(r);
         }
         CHECK(ok);
         close_session(f, sid);
      }
   }
   // a single chmod of a link that a forged line shows as a file
   MockFtpServer srv;
   ftp_trap_tree(srv, "link", "../precious/keep.txt", "a\n-rwxr-xr-x 2 u g 40 Jan  1  2020 link");
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   MutCall c = m_chmod(f, sid, "victim/link", "777");
   CHECK_CALL("ftp chmod of a forged file line", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(!srv.Saw("CHMOD"));
   close_session(f, sid);
}

// A link whose target starts with a newline is printed with nothing after the arrow, and is
// read as a link named "link -> ". The line forged for "link" then has no second one of its
// name, and must not be believed. The rest of the target is a line which no parser reads:
// a walk refuses the whole directory, a single chmod judges the entry.
static void test_ftp_newline_target_link()
{
   for(int op = 0; op < TRAP_OPS; op++) {
      MockFtpServer srv;
      ftp_trap_tree(srv, "link", "\n/../../precious", "a\ndrwxr-xr-x 2 u g 40 Jan  1  2020 link");
      srv.tree.AddDir("/home/alice/victim/\n");   // so that the link leads there
      RemoteFixture f;
      xstring sid;
      open_alice(f, srv, sid);
      ScanRun r;
      run_trap(f, sid, r, op);
      const bool ok = r.st.ok() && r.op.state == LFTP_API_FS_FAILED
                      && r.op.error_code == LFTP_API_ERR_REMOTE_PROTOCOL && !ftp_changed(srv)
                      && exists_in(srv, "/home/alice/precious/keep.txt");
      if(!ok) {
         (void)fprintf(stderr, "newline target, operation %d, sentinel %s\n", op,
                       exists_in(srv, "/home/alice/precious/keep.txt") && !srv.Saw("keep.txt") ? "untouched" : "CHANGED");
         show_run(r);
      }
      CHECK(ok);
      close_session(f, sid);
   }
   // a single chmod of such a link, shown as a file by the forged line
   MockFtpServer srv;
   ftp_trap_tree(srv, "link", "\n/../../precious/keep.txt", "a\n-rwxr-xr-x 2 u g 40 Jan  1  2020 link");
   srv.tree.AddDir("/home/alice/victim/\n");
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   MutCall c = m_chmod(f, sid, "victim/link", "777");
   CHECK_CALL("ftp chmod of a forged file line", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(!srv.Saw("CHMOD"));
   close_session(f, sid);
}

// A link named "x ->" is printed as "x -> -> ../precious" and read as a link "x": a line
// forged for "x ->" is then the only one of that name.
static void test_ftp_arrow_end_link()
{
   static const char *const names[] = { "x ->", " ->" };
   static const char *const targets[] = { "../precious", "\n/../../precious" };
   for(int n = 0; n < 2; n++) for(int t = 0; t < 2; t++) {
      for(int op = 0; op < TRAP_OPS; op++) {
         MockFtpServer srv;
         xstring line, path;
         line.setf("a\ndrwxr-xr-x 2 u g 40 Jan  1  2020 %s", names[n]);
         path.setf("victim/%s", names[n]);
         ftp_trap_tree(srv, names[n], targets[t], line);
         if(t == 1)
            srv.tree.AddDir("/home/alice/victim/\n");
         RemoteFixture f;
         xstring sid;
         open_alice(f, srv, sid);
         ScanRun r;
         run_trap(f, sid, r, op);
         // a target that starts with a newline leaves a line which no parser reads
         const bool refused = (t == 1 ? r.op.error_code == LFTP_API_ERR_REMOTE_PROTOCOL && !ftp_changed(srv)
                                      : r.op.items_failed >= 1 && has_error(r, path, LFTP_API_ERR_REMOTE_PROTOCOL));
         const bool ok = r.st.ok() && r.op.state == LFTP_API_FS_FAILED && refused && !srv.Saw("keep.txt")
                         && exists_in(srv, "/home/alice/precious/keep.txt");
         if(!ok) {
            (void)fprintf(stderr, "name \"%s\", target %d, operation %d, sentinel %s\n", names[n], t, op,
                          exists_in(srv, "/home/alice/precious/keep.txt") && !srv.Saw("keep.txt") ? "untouched" : "CHANGED");
            show_run(r);
         }
         CHECK(ok);
         close_session(f, sid);
      }
      // a single chmod of such a link, shown as a file by the forged line
      MockFtpServer srv;
      xstring line, path, target;
      line.setf("a\n-rwxr-xr-x 2 u g 40 Jan  1  2020 %s", names[n]);
      path.setf("victim/%s", names[n]);
      target.setf("%s/keep.txt", targets[t]);
      ftp_trap_tree(srv, names[n], target, line);
      if(t == 1)
         srv.tree.AddDir("/home/alice/victim/\n");
      RemoteFixture f;
      xstring sid;
      open_alice(f, srv, sid);
      MutCall c = m_chmod(f, sid, path, "777");
      CHECK_CALL("ftp chmod of a link that ends in an arrow", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
      CHECK(!srv.Saw("CHMOD"));
      close_session(f, sid);
   }
   // an ordinary file with an arrow in its name refuses only itself
   MockFtpServer srv;
   srv.tree.AddFile("/home/alice/plain/a -> b", "x");
   srv.tree.AddFile("/home/alice/plain/a", "x");
   srv.tree.AddFile("/home/alice/plain/b", "x");
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   ScanRun r;
   s_rm(f, sid, r, "plain/*", true, false);
   CHECK_RUN(r, r.op.state == LFTP_API_FS_FAILED && r.op.items_ok == 2 && r.op.items_failed == 1
                && has_error(r, "plain/a -> b", LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(exists_in(srv, "/home/alice/plain/a -> b") && !exists_in(srv, "/home/alice/plain/a")
         && !exists_in(srv, "/home/alice/plain/b"));
   close_session(f, sid);
}

static void test_http_recursive()
{
   MockHttpServer srv;
   srv.EnablePropfind();   // a directory is removed only if the server says that it is empty
   srv.tree.AddFile("/pub/clean/x", "x");
   srv.tree.AddFile("/pub/clean/s/y", "y");
   srv.tree.AddFile("/pub/tree/a", "a");
   srv.tree.AddFile("/pub/tree/sub/b", "b");
   srv.tree.AddFile("/pub/tree/coll/k", "k");
   srv.ListWithoutSlash("/pub/tree/coll");
   srv.tree.AddFile("/pub/tree/lnk", "listed as a file");
   srv.AddRedirect("/pub/tree/lnk", 302, "/pub/clean/x");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   ScanRun r;
   s_chmod(f, sid, r, "clean", "700");
   CHECK(!r.st.ok() && r.st.code == LFTP_API_ERR_REMOTE_PROTOCOL);
   // what the server calls a collection or redirects is no plain file: it and its parents stay
   s_rm(f, sid, r, "tree", false, true);
   CHECK_RUN(r, r.op.state == LFTP_API_FS_FAILED && r.op.items_ok == 3 && r.op.items_failed == 3);
   CHECK(has_error(r, "tree/coll", LFTP_API_ERR_INVALID_ARGUMENT)
         && has_error(r, "tree/lnk", LFTP_API_ERR_INVALID_ARGUMENT) && has_error(r, "tree", LFTP_API_ERR_CONFLICT));
   CHECK(!srv.Saw("DELETE /pub/tree/coll") && !srv.Saw("DELETE /pub/tree/lnk") && !srv.Saw("DELETE /pub/tree/ "));
   CHECK(!srv.tree.Has("/pub/tree/a") && !srv.tree.Has("/pub/tree/sub") && srv.tree.Has("/pub/tree/coll/k"));
   // files first, then the directories that held them
   s_rm(f, sid, r, "clean", false, true);
   CHECK_RUN(r, run_done(r, 4));
   const char *log = srv.log.get();
   const char *y = strstr(log, "DELETE /pub/clean/s/y ");
   const char *s = strstr(log, "DELETE /pub/clean/s/ ");
   const char *x = strstr(log, "DELETE /pub/clean/x ");
   const char *top = strstr(log, "DELETE /pub/clean/ ");
   CHECK(y && s && x && top && y < s && s < top && x < top);
   CHECK(!srv.tree.Has("/pub/clean/x"));
   close_session(f, sid);
}

// The index is not the whole directory. A DELETE of the collection would take the
// entry that was not walked, so the server is asked and the directory stays.
static void test_http_recursive_keeps_the_unlisted()
{
   MockHttpServer srv;
   srv.EnablePropfind();
   srv.tree.AddFile("/pub/t/a", "a");
   srv.tree.AddFile("/pub/t/s/unseen", "kept");
   srv.HideFromIndex("/pub/t/s/unseen");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   ScanRun r;
   s_rm(f, sid, r, "t", false, true);
   CHECK_RUN(r, r.op.state == LFTP_API_FS_FAILED);
   CHECK(has_error(r, "t/s", LFTP_API_ERR_REMOTE_PROTOCOL) && has_error(r, "t", LFTP_API_ERR_CONFLICT));
   CHECK(srv.tree.Has("/pub/t/s/unseen") && !srv.tree.Has("/pub/t/a"));
   CHECK(!srv.Saw("DELETE /pub/t/s/ ") && !srv.Saw("DELETE /pub/t/ "));
   close_session(f, sid);
}

// ---- the question of an HTTP rmdir, on a core session of its own ------------

static FileAccess *http_session(const MockHttpServer &srv)
{
   FileAccess *s = FileAccess::New("http");
   s->Connect("127.0.0.1", xstring::format("%d", srv.Port()));
   s->Chdir("/pub", false);
   return s;
}

static void step(MockHttpServer &srv)
{
   srv.Step();
   SMTask::Schedule();
   SMTask::CollectGarbage();
   srv.Step();
   usleep(300);
}

template<typename F> static void step_until(MockHttpServer &srv, const char *what, F done)
{
   for(int i = 0; i < PUMP_LIMIT; i++) {
      if(done())
         return;
      step(srv);
   }
   fail_wait(what);
}

// Runs a removal to its end. Each of the first `old` answers lies for 20 s
// (of lftp's clock) before the connection for the DELETE is made; `appears` is
// a file which another client makes in that minute. The server closes after
// every answer, so the answer has been taken when the connection is gone.
static void remove_with_old_answers(MockHttpServer &srv, FileAccess *s, int old, const char *appears)
{
   bool connected = false;
   step_until(srv, "the removal to end", [&] {
      if(s->Done() != FileAccess::IN_PROGRESS)
         return true;
      if(s->IsConnected())
         connected = true;
      else if(connected && old > 0) {
         connected = false;
         old--;
         if(appears && !srv.tree.Has(appears))
            srv.tree.AddFile(appears, "new");
         for(int i = 0; i < PUMP_LIMIT && s->IsConnected() != 2 && s->Done() == FileAccess::IN_PROGRESS; i++) {
            SMTask::UpdateNow();
            SMTask::now += TimeDiff(20, 0);
            SMTask::Roll(s);
            usleep(300);
         }
      }
      return false;
   });
}

// An answer which has grown old is asked for again: twice. The third one ends the
// removal, far below net:max-retries. A new removal starts to count again.
static void test_http_rmdir_old_answer()
{
   assert(ResMgr::Set("net:max-retries", 0, "100") == 0);
   struct { const char *appears; int old; int questions; int deletes; } const cases[] = {
      { "/pub/x/new", 1, 2, 0 },   // something is there now: it stays
      { 0, 1, 2, 1 },              // still empty: removed after all
      { 0, 2, 3, 1 },              // twice too old
      { 0, 1000, 3, 0 },           // always too old: it ends
   };
   for(int dir = 0; dir < 2; dir++) {
      for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
         if(!dir && cases[i].appears)
            continue;
         const FileAccess::open_mode mode = dir ? FileAccess::REMOVE_DIR : FileAccess::REMOVE;
         MockHttpServer srv;
         srv.EnablePropfind();
         srv.close_each = true;
         if(dir)
            srv.tree.AddDir("/pub/x");
         else
            srv.tree.AddFile("/pub/x", "data");
         SMTaskRef<FileAccess> s(http_session(srv));
         for(int round = 0; round < 2; round++) {
            srv.log.set("");
            s->Open("x", mode);
            remove_with_old_answers(srv, s.get_non_const(), cases[i].old, cases[i].appears);
            CHECK(srv.Count("DELETE ") == cases[i].deletes);
            CHECK(srv.Count("PROPFIND ") == cases[i].questions);
            if(cases[i].old > 2)
               CHECK(s->Done() == FileAccess::NO_ACCESS
                     && strstr(s->StrError(s->Done()), "the server answers too slowly (x)") != 0);
            else
               CHECK((s->Done() == FileAccess::OK) == (cases[i].deletes == 1));
            CHECK(srv.tree.Has("/pub/x") == (cases[i].deletes == 0));
            s->Close();
            if(cases[i].appears)
               break;
            if(cases[i].deletes) {
               if(dir)
                  srv.tree.AddDir("/pub/x");
               else
                  srv.tree.AddFile("/pub/x", "data");
            }
         }
      }
   }
   assert(ResMgr::Set("net:max-retries", 0, "1") == 0);
}

// Requests for information are pipelined. A session closed while one is still
// unanswered does not take that answer for the one to its next question.
static void test_http_rmdir_after_cut_info()
{
   assert(ResMgr::Set("http:use-propfind", 0, "yes") == 0);
   MockHttpServer srv;
   srv.EnablePropfind();
   srv.tree.AddFile("/pub/a", "data");
   srv.tree.AddDir("/pub/b");
   srv.tree.AddFile("/pub/x/kept", "kept");
   SMTaskRef<FileAccess> s(http_session(srv));
   FileSet set;
   static const char *const names[] = { "a", "b", "x" };
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
      FileInfo *fi = new FileInfo(names[i]);
      fi->Need(FileInfo::TYPE);
      set.Add(fi);
   }
   srv.HoldMethod("PROPFIND /pub/x");
   s->GetInfoArray(&set);
   step_until(srv, "the request for x", [&] { return srv.Saw("PROPFIND /pub/x"); });
   step_until(srv, "the reply for b", [&] { return s->GetPos() > 0; });
   s->Close();
   srv.Release();   // the reply for x comes late
   for(int i = 0; i < 20; i++) {
      srv.Step();
      usleep(1000);
   }
   s->Open("x", FileAccess::REMOVE_DIR);
   step_until(srv, "the removal to end", [&] { return s->Done() != FileAccess::IN_PROGRESS; });
   CHECK(srv.tree.Has("/pub/x/kept"));
   CHECK(!srv.Saw("DELETE "));
   CHECK(s->Done() == FileAccess::NO_ACCESS && strstr(s->StrError(s->Done()), "directory not empty") != 0);
   s->Close();

   // information which has all come leaves the connection for the next request
   FileSet again;
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
      FileInfo *fi = new FileInfo(names[i]);
      fi->Need(FileInfo::TYPE);
      again.Add(fi);
   }
   s->GetInfoArray(&again);
   step_until(srv, "the information", [&] { return s->Done() != FileAccess::IN_PROGRESS; });
   CHECK(s->Done() == FileAccess::OK);
   s->Close();
   const int connections = srv.accepted;
   s->Open("b", FileAccess::REMOVE_DIR);
   step_until(srv, "the removal of b", [&] { return s->Done() != FileAccess::IN_PROGRESS; });
   CHECK(s->Done() == FileAccess::OK && !srv.tree.Has("/pub/b"));
   CHECK(srv.accepted == connections);
   s->Close();
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// A session of higher priority takes the connection while half an answer has
// been read: the next answer is read from its start.
static void test_http_rmdir_taken_over()
{
   assert(ResMgr::Set("net:max-retries", 0, "3") == 0);
   assert(ResMgr::Set("net:reconnect-interval-base", 0, "0") == 0);
   assert(ResMgr::Set("net:connection-limit", 0, "1") == 0);
   MockHttpServer srv;
   srv.EnablePropfind();
   srv.tree.AddDir("/pub/empty");
   srv.tree.AddDir("/pub/other");
   static const char body[] =
      "<?xml version=\"1.0\"?>\n<D:multistatus xmlns:D=\"DAV:\">\n<D:response><D:href>/pub/empty/</D:href>"
      "<D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop>"
      "<D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>\n</D:multistatus>\n";
   xstring half;
   half.setf("HTTP/1.1 207 Multi-Status\r\nContent-Type: text/xml\r\nContent-Length: %d\r\n\r\n",
             static_cast<int>(strlen(body)));
   half.append(body, strlen(body) / 2);
   srv.SetPropfindReply(half);

   SMTaskRef<FileAccess> low(http_session(srv));
   low->Open("empty", FileAccess::REMOVE_DIR);
   step_until(srv, "half an answer", [&] { return low->GetPos() > 0; });
   xstring whole;   // from now on PROPFIND is answered as usual
   whole.set("");
   srv.SetPropfindReply(whole);
   SMTaskRef<FileAccess> high(http_session(srv));
   high->SetPriority(1);
   high->Open("other", FileAccess::REMOVE_DIR);
   step_until(srv, "both removals to end", [&] {
      return low->Done() != FileAccess::IN_PROGRESS && high->Done() != FileAccess::IN_PROGRESS;
   });
   CHECK(srv.Count("PROPFIND /pub/empty/") == 2);   // it was taken over
   CHECK(low->Done() == FileAccess::OK && high->Done() == FileAccess::OK);
   CHECK(!srv.tree.Has("/pub/empty") && !srv.tree.Has("/pub/other"));
   low->Close();
   high->Close();
   assert(ResMgr::Set("net:connection-limit", 0, "0") == 0);
   assert(ResMgr::Set("net:reconnect-interval-base", 0, "15") == 0);
   assert(ResMgr::Set("net:max-retries", 0, "1") == 0);
}

// ---- the question before an HTTP DELETE --------------------------------------

#define A_207(response) \
   "<?xml version=\"1.0\"?>\n<D:multistatus xmlns:D=\"DAV:\">\n<D:response>" response "</D:response>\n</D:multistatus>\n"

static void raw_207(xstring &out, const char *body)
{
   out.setf("HTTP/1.1 207 Multi-Status\r\nContent-Type: text/xml\r\nContent-Length: %d\r\n\r\n%s",
            static_cast<int>(strlen(body)), body);
}

// The API's own look can take a collection for a file (a HEAD which succeeds).
// What the question of core finds then has the codes of the API's check.
static void test_http_rm_question_errors()
{
   MockHttpServer srv;
   srv.EnablePropfind();
   srv.tree.AddFile("/pub/x", "data");
   srv.tree.AddFile("/pub/y", "data");
   srv.tree.AddFile("/pub/z", "data");
   xstring reply;
   raw_207(reply, A_207("<D:href>/pub/x/</D:href><D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype>"
                        "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>"));
   srv.SetPropfind0Reply(reply, false, "/pub/x");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   MutCall c = m_rm(f, sid, "x");
   CHECK_CALL("rm what turns out to be a collection", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
   // in the words of the API's own check
   CHECK(strstr(S(c.op.error_message), "not a plain file: a directory is removed with rm and recursive") != 0);
   CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/x"));
   reply.set("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n");
   srv.SetPropfind0Reply(reply, false, "/pub/y");
   c = m_rm(f, sid, "y");
   CHECK_CALL("rm where the server does not tell", c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
   CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/y"));
   c = m_rm(f, sid, "z");
   CHECK_CALL("rm a file", c, c.done());
   CHECK(srv.Saw("DELETE /pub/z ") && !srv.tree.Has("/pub/z"));
   close_session(f, sid);
}

static void make_it_a_dir(MockHttpServer &srv)
{
   srv.tree.Remove("/pub/x");
   srv.tree.AddFile("/pub/x/kept", "kept");
}

// The next question of s goes out with lftp's clock `shift` seconds off: to the
// answer it then looks as if it was asked that long ago (shift<0), or as if the
// clock has been set back since (shift>0). A new connection can be made here with
// shift>0 only: with the clock before the time at which it was stopped, the timer
// which delays a reconnection has not run out.
static void ask_shifted(FileAccess *s, int shift)
{
   for(int i = 0; i < PUMP_LIMIT; i++) {
      SMTask::UpdateNow();
      SMTask::now += TimeDiff(shift, 0);
      SMTask::Roll(s);
      if(s->IsConnected() == 2 || s->Done() != FileAccess::IN_PROGRESS)
         break;
      usleep(300);
   }
   SMTask::UpdateNow();
}

// Opens a removal on a session which has reached the server before, so that the
// first question can be sent without a turn of the other tasks.
static void open_removal(MockHttpServer &srv, FileAccess *s, const char *name, FileAccess::open_mode mode)
{
   srv.tree.AddFile("/pub/first", "data");
   s->Open("first", FileAccess::REMOVE);
   step_until(srv, "the first removal", [&] { return s->Done() != FileAccess::IN_PROGRESS; });
   CHECK(s->Done() == FileAccess::OK);
   s->Close();
   srv.log.set("");
   s->Open(name, mode);
}

// An answer counts only if its question was sent a short while ago: a job which
// was suspended meanwhile reads a waiting answer late. It is asked for again,
// and here there is something else under the name by then.
static void test_http_remove_late_answer()
{
   assert(ResMgr::Set("net:max-retries", 0, "3") == 0);
   static const struct { bool dir; int shift; int questions; bool fragile; } cases[] = {
      { false, -60, 2, false },   // long ago
      { false, 60, 2, false },    // the clock was set back
      { false, -20, 1, false },   // a slow server: taken
      { true, -60, 2, false },    // the question of rmdir
      // a session which gives up where a reply is cut (get -E after a temporary redirect)
      { false, -60, 2, true },
      { true, -60, 2, true },
   };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      MockHttpServer srv;
      srv.EnablePropfind();
      if(cases[i].dir)
         srv.tree.AddDir("/pub/x");
      else
         srv.tree.AddFile("/pub/x", "data");
      SMTaskRef<FileAccess> s(http_session(srv));
      if(cases[i].fragile)
         s->SetFragile();
      open_removal(srv, s.get_non_const(), "x", cases[i].dir ? FileAccess::REMOVE_DIR : FileAccess::REMOVE);
      ask_shifted(s.get_non_const(), cases[i].shift);
      for(int k = 0; k < 5; k++) {   // the request leaves lftp
         SMTask::Schedule();
         usleep(300);
      }
      for(int k = 0; k < 20; k++) {   // the server answers, lftp does not read yet
         srv.Step();
         usleep(1000);
      }
      CHECK(srv.Count("PROPFIND ") == 1);
      const bool change = cases[i].questions > 1;
      if(change) {
         if(cases[i].dir)
            srv.tree.AddFile("/pub/x/kept", "kept");
         else
            make_it_a_dir(srv);
      }
      step_until(srv, "the removal to end", [&] { return s->Done() != FileAccess::IN_PROGRESS; });
      CHECK(srv.Count("PROPFIND ") == cases[i].questions);
      if(change) {
         CHECK(s->Done() == FileAccess::NO_ACCESS && !srv.Saw("DELETE "));
         CHECK(srv.tree.Has("/pub/x/kept"));
      } else {
         CHECK(s->Done() == FileAccess::OK && !srv.tree.Has("/pub/x"));
      }
      s->Close();
   }
}

// A server whose every answer comes too late: the third one ends the removal.
static void test_http_remove_late_always()
{
   assert(ResMgr::Set("net:max-retries", 0, "100") == 0);
   for(int dir = 0; dir < 2; dir++) {
      MockHttpServer srv;
      srv.EnablePropfind();
      if(dir)
         srv.tree.AddDir("/pub/x");
      else
         srv.tree.AddFile("/pub/x", "data");
      srv.close_each = true;
      SMTaskRef<FileAccess> s(http_session(srv));
      open_removal(srv, s.get_non_const(), "x", dir ? FileAccess::REMOVE_DIR : FileAccess::REMOVE);
      ask_shifted(s.get_non_const(), 60);
      bool connected = true;
      int again = 0;   // without an end of the tries the test ends all the same
      step_until(srv, "the removal to end", [&] {
         if(s->Done() != FileAccess::IN_PROGRESS)
            return true;
         if(s->IsConnected())
            connected = true;
         else if(connected && ++again <= 8) {
            connected = false;
            ask_shifted(s.get_non_const(), 60);
         }
         return false;
      });
      CHECK(s->Done() == FileAccess::NO_ACCESS
            && strstr(s->StrError(s->Done()), "the server answers too slowly (x)") != 0);
      CHECK(srv.Count("PROPFIND ") == 3);
      CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/x"));
      s->Close();
   }
   assert(ResMgr::Set("net:max-retries", 0, "1") == 0);
}

// NO_FILE says that the name is removed only after a DELETE of the same removal
// whose reply was lost.
static void test_http_remove_absent()
{
   assert(ResMgr::Set("net:max-retries", 0, "3") == 0);
   assert(ResMgr::Set("net:reconnect-interval-base", 0, "0") == 0);
   MockHttpServer srv;
   srv.EnablePropfind();
   srv.tree.AddFile("/pub/x", "data");
   srv.tree.AddFile("/pub/y", "data");
   SMTaskRef<FileAccess> s(http_session(srv));
   static const struct { const char *name; int result; bool absent; } cases[] = {
      { "x", FileAccess::OK, false },
      { "gone", FileAccess::NO_FILE, false },   // the DELETE of x does not count here
      { "y", FileAccess::NO_FILE, true },       // its reply is lost
      { "gone", FileAccess::NO_FILE, false },
   };
   srv.LoseDoneDeletes(1, "/pub/y");
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      s->Open(cases[i].name, FileAccess::REMOVE);
      step_until(srv, "the removal to end", [&] { return s->Done() != FileAccess::IN_PROGRESS; });
      CHECK(s->Done() == cases[i].result);
      CHECK(s->NoFileMeansAbsent() == cases[i].absent);
      s->Close();
   }
   assert(ResMgr::Set("net:reconnect-interval-base", 0, "15") == 0);
   assert(ResMgr::Set("net:max-retries", 0, "1") == 0);
}

// A proxy which has no copy of the answer says 504: the server has refused
// nothing, and nothing is said about the name.
static void test_http_remove_only_if_cached()
{
   assert(ResMgr::Set("http:cache-control", 0, "only-if-cached") == 0);
   xstring reply;
   reply.set("HTTP/1.1 504 Gateway Timeout\r\nContent-Length: 0\r\n\r\n");
   for(int dir = 0; dir < 2; dir++) {
      MockHttpServer srv;
      srv.EnablePropfind();
      if(dir) {
         srv.tree.AddDir("/pub/x");
         srv.SetPropfindReply(reply);
      } else {
         srv.tree.AddFile("/pub/x", "data");
         srv.SetPropfind0Reply(reply);
      }
      SMTaskRef<FileAccess> s(http_session(srv));
      s->Open("x", dir ? FileAccess::REMOVE_DIR : FileAccess::REMOVE);
      step_until(srv, "the removal to end", [&] { return s->Done() != FileAccess::IN_PROGRESS; });
      CHECK(s->Done() == FileAccess::NO_ACCESS && strstr(s->StrError(s->Done()), "only-if-cached") != 0);
      CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/x"));
      s->Close();
   }
   assert(ResMgr::Set("http:cache-control", 0, "") == 0);
}

// Runs a removal to its end. The answers whose bit is set in `old` (bit 0: the
// first) lie for 20 s before the next request is made; `change` is called
// then. The server closes after every answer.
static void remove_aging(MockHttpServer &srv, FileAccess *s, unsigned old, void (*change)(MockHttpServer &))
{
   bool connected = false;
   step_until(srv, "the removal to end", [&] {
      if(s->Done() != FileAccess::IN_PROGRESS)
         return true;
      if(s->IsConnected())
         connected = true;
      else if(connected) {
         connected = false;
         if(old & 1) {
            if(change)
               change(srv);
            for(int i = 0; i < PUMP_LIMIT && s->IsConnected() != 2 && s->Done() == FileAccess::IN_PROGRESS; i++) {
               SMTask::UpdateNow();
               SMTask::now += TimeDiff(20, 0);
               SMTask::Roll(s);
               usleep(300);
            }
         }
         old >>= 1;
      }
      return false;
   });
}

// An answer which has grown old lets no request go: the questions come again.
static void test_http_rm_old_answer()
{
   assert(ResMgr::Set("net:max-retries", 0, "4") == 0);
   static const struct { bool dav; unsigned old; bool change; int questions, heads; } cases[] = {
      { true, 1, false, 2, 0 },    // PROPFIND
      { true, 1, true, 2, 0 },     // a directory by now
      { false, 1, false, 2, 1 },   // the 405
      { false, 2, false, 2, 2 },   // the HEAD
      { false, 2, true, 2, 2 },
   };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      MockHttpServer srv;
      if(cases[i].dav)
         srv.EnablePropfind();
      srv.close_each = true;
      srv.tree.AddFile("/pub/x", "data");
      SMTaskRef<FileAccess> s(http_session(srv));
      s->Open("x", FileAccess::REMOVE);
      remove_aging(srv, s.get_non_const(), cases[i].old, cases[i].change ? make_it_a_dir : 0);
      const int done = s->Done();
      CHECK(srv.Count("PROPFIND /pub/x ") == cases[i].questions);
      CHECK(srv.Count("HEAD /pub/x ") == cases[i].heads);
      CHECK(srv.Count("DELETE ") == (cases[i].change ? 0 : 1));
      if(cases[i].change)
         CHECK(done < 0 && strstr(s->StrError(done), "is a directory") != 0 && srv.tree.Has("/pub/x/kept"));
      else
         CHECK(done == FileAccess::OK && !srv.tree.Has("/pub/x"));
      s->Close();
   }
   assert(ResMgr::Set("net:max-retries", 0, "1") == 0);
}

// The clock is set back while the answer waits: from the future is old, too.
static void test_http_remove_answer_from_the_future()
{
   assert(ResMgr::Set("net:max-retries", 0, "4") == 0);
   static const struct { FileAccess::open_mode mode; bool dav; const char *request; } cases[] = {
      { FileAccess::REMOVE_DIR, true, "PROPFIND /pub/x/ " },
      { FileAccess::REMOVE, true, "PROPFIND /pub/x " },
      { FileAccess::REMOVE, false, "HEAD /pub/x " },
   };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      MockHttpServer srv;
      if(cases[i].dav)
         srv.EnablePropfind();
      if(cases[i].mode == FileAccess::REMOVE_DIR)
         srv.tree.AddDir("/pub/x");
      else
         srv.tree.AddFile("/pub/x", "data");
      SMTaskRef<FileAccess> s(http_session(srv));
      s->Open("x", cases[i].mode);
      // the answer is taken when the session, with the request out, is idle
      // again (without PROPFIND: the second time)
      step_until(srv, "the answer", [&] {
         return srv.Saw(cases[i].request) && !strcmp(s->CurrentStatus(), "Connection idle");
      });
      if(cases[i].mode == FileAccess::REMOVE_DIR)
         srv.tree.AddFile("/pub/x/kept", "kept");
      else
         make_it_a_dir(srv);
      SMTask::now += TimeDiff(-3600, 0);
      SMTask::Roll(s.get_non_const());
      step_until(srv, "the removal to end", [&] { return s->Done() != FileAccess::IN_PROGRESS; });
      CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/x/kept"));
      CHECK(s->Done() == FileAccess::NO_ACCESS);
      s->Close();
   }
   assert(ResMgr::Set("net:max-retries", 0, "1") == 0);
}

// One of several pipelined requests for information is answered with 416 while
// the one after it is unanswered: that connection is given up, and the file is
// asked about again over a new one. closed: the session is closed before that
// answer comes, which is then not taken for the one to the question of rmdir.
static void test_http_remove_after_416_info()
{
   assert(ResMgr::Set("http:use-propfind", 0, "yes") == 0);
   for(int closed = 0; closed < 2; closed++) {
      MockHttpServer srv;
      srv.EnablePropfind();
      srv.tree.AddFile("/pub/a", "data");
      srv.tree.AddFile("/pub/b", "data");
      srv.tree.AddFile("/pub/x/kept", "kept");
      xstring reply;
      reply.set("HTTP/1.1 416 Requested Range Not Satisfiable\r\nContent-Length: 0\r\n\r\n");
      srv.SetPropfind0Reply(reply, false, "/pub/b");
      SMTaskRef<FileAccess> s(http_session(srv));
      FileSet set;
      static const char *const names[] = { "a", "b", "x" };
      for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
         FileInfo *fi = new FileInfo(names[i]);
         fi->Need(FileInfo::TYPE);
         set.Add(fi);
      }
      srv.HoldMethod("PROPFIND /pub/x");
      s->GetInfoArray(&set);
      step_until(srv, "the second question about x", [&] { return srv.Count("PROPFIND /pub/x ") == 2; });
      CHECK(srv.Saw("c1 PROPFIND /pub/x ") && srv.Saw("c2 PROPFIND /pub/x "));
      if(closed)
         s->Close();
      srv.Release();   // the answer to the second question
      if(!closed) {
         step_until(srv, "the information", [&] { return s->Done() != FileAccess::IN_PROGRESS; });
         CHECK(s->Done() == FileAccess::OK);
         const FileInfo *a = set.FindByName("a"), *x = set.FindByName("x");
         CHECK(a && a->Has(FileInfo::TYPE) && a->filetype == FileInfo::NORMAL);
         CHECK(x && x->Has(FileInfo::TYPE) && x->filetype == FileInfo::DIRECTORY);
         s->Close();
      }
      for(int i = 0; i < 20; i++) {
         srv.Step();
         usleep(1000);
      }
      s->Open("x", FileAccess::REMOVE_DIR);
      step_until(srv, "the removal to end", [&] { return s->Done() != FileAccess::IN_PROGRESS; });
      CHECK(srv.tree.Has("/pub/x/kept"));
      CHECK(!srv.Saw("DELETE "));
      CHECK(s->Done() == FileAccess::NO_ACCESS && strstr(s->StrError(s->Done()), "directory not empty") != 0);
      s->Close();
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// A change that is still scanning, and one with a change in flight: cancel, close and destroy
// (how: 0 close, 1 destroy, 2 cancel). Nothing more is sent, and the memory is given back.
static void ftp_change_lifecycle(int how, bool changing)
{
   MockFtpServer srv;
   change_tree(srv);
   const int pooled = pool_count();
   RemoteFixture *f = new RemoteFixture;
   xstring sid, id;
   open_alice(*f, srv, sid);
   if(changing)
      srv.stall_verb.set("DELE");
   else
      srv.stall_data = true;
   const char *paths[1] = { "tree" };
   lftp_api_fs_rm_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = 1;
   p.recursive = 1;
   ApiFsOperation op;
   assert(f->fs.StartRm(sid, p, &op).ok());
   id.set(S(op.op_id));
   wait_log(*f, srv, changing ? " DELE " : " LIST");
   pump_n(*f, 30);
   assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING && op.items_ok == 0);
   if(how == 0) {
      close_session(*f, sid);
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
   } else if(how == 2) {
      assert(f->fs.CancelOperation(id).ok());
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
   }
   if(how != 1) {
      CHECK(f->fs.ResultBytesInUse() == 0);
      pump_n(*f, 50);
      CHECK(f->fs.IdleWorkerCount() == 0);
      assert(f->fs.ReleaseOperation(id).ok());
      if(how != 0)
         close_session(*f, sid);
   }
   delete f;
   SMTask::CollectGarbage();
   for(int i = 0; i < 20; i++) {
      srv.Step();
      SMTask::Schedule();
      usleep(300);
   }
   CHECK(srv.Count(" DELE ") == (changing ? 1 : 0) && !ftp_command(srv, "RMD"));
   CHECK(pool_count() == pooled);
}

static int count_lines(const char *log_path_arg, const char *needle)
{
   xstring log_path, text;
   log_path.set(log_path_arg);
   read_text(log_path, text);
   int n = 0;
   for(const char *p = text.get(); (p = strstr(p, needle)) != 0; p += strlen(needle))
      n++;
   return n;
}

static void sftp_change_lifecycle(int how, bool changing)
{
   Dirs d;
   set_sftp_program(changing ? "stallremove" : "stall", d.sub("sftp.log"));
   RemoteFixture *f = new RemoteFixture;
   xstring sid, id;
   open_mock_verified(*f, "sftp", sid);
   const char *paths[1] = { changing ? "clean" : "sub" };
   lftp_api_fs_rm_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = 1;
   p.recursive = 1;
   ApiFsOperation op;
   assert(f->fs.StartRm(sid, p, &op).ok());
   id.set(S(op.op_id));
   wait_sftp_log(*f, d.sub("sftp.log"), changing ? "REMOVE " : "OPENDIR");
   pump_n(*f, 30);
   assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING && op.items_ok == 0);
   if(how == 0) {
      close_session(*f, sid);
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
   } else if(how == 2) {
      assert(f->fs.CancelOperation(id).ok());
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
   }
   if(how != 1) {
      CHECK(f->fs.ResultBytesInUse() == 0);
      pump_n(*f, 50);
      assert(f->fs.ReleaseOperation(id).ok());
      if(how != 0)
         close_session(*f, sid);
   }
   delete f;
   SMTask::CollectGarbage();
   CHECK(count_lines(d.sub("sftp.log"), "REMOVE ") == (changing ? 1 : 0));
   CHECK(count_lines(d.sub("sftp.log"), "RMDIR ") == 0);
}

static void test_recursive_lifecycle()
{
   for(int how = 0; how < 3; how++) {
      for(int changing = 0; changing < 2; changing++) {
         ftp_change_lifecycle(how, changing != 0);
         sftp_change_lifecycle(how, changing != 0);
      }
   }
}

// ---------------------------------------------------------------------------
// A parent that is a file, a quoted "~", a redirect given to mmv
// ---------------------------------------------------------------------------

// A server answers the listing of a file with the file itself: it is no directory that could hold
// "file/file". Every scan puts a good operand first: nothing at all is changed.
static void test_ftp_file_as_parent()
{
   MockFtpServer srv;
   change_tree(srv);
   srv.tree.AddFile("/home/alice/b.txt", "b");
   srv.tree.AddLink("/home/alice/dlink", "keep");
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   ScanRun r;
   s_rm(f, sid, r, "tree", false, true, 0, "b.txt/b.txt");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_chmod(f, sid, r, "tree", "700", "b.txt/b.txt");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_rm(f, sid, r, "tree/a", true, false, 0, "b.txt/b.txt");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_mmv(f, sid, r, "tree/a", "keep", false, "b.txt/b.txt");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   MutCall c = m_chmod(f, sid, "b.txt/b.txt", "700");
   CHECK(c.failed_with(LFTP_API_ERR_NOT_FOUND) && c.op.items_ok == 0);
   c = m_mv(f, sid, "tree/a", "b.txt/new");
   CHECK(c.failed_with(LFTP_API_ERR_NOT_FOUND) && c.op.items_ok == 0);
   CHECK(!ftp_changed(srv));
   CHECK(exists_in(srv, "/home/alice/tree/a") && exists_in(srv, "/home/alice/b.txt"));
   // a link to a directory is a parent all the same, also once the listing that shows it as a
   // link is in the cache
   xstring id;
   CHECK(run_list(f, sid, list_params("", false, true), id).state == LFTP_API_FS_DONE);
   c = m_chmod(f, sid, "dlink/precious", "640");
   CHECK(c.done());
   c = m_mv(f, sid, "tree/a", "dlink/a");
   CHECK(c.done() && exists_in(srv, "/home/alice/keep/a"));
   s_chmod(f, sid, r, "dlink/precious", "600");
   CHECK_RUN(r, run_done(r, 1));
   s_mmv(f, sid, r, "dlink/a", "tree");
   CHECK_RUN(r, run_done(r, 1));
   s_rm(f, sid, r, "dlink/precious", true, true);
   CHECK_RUN(r, run_done(r, 1));
   CHECK(exists_in(srv, "/home/alice/tree/a") && !exists_in(srv, "/home/alice/keep/precious"));
   close_session(f, sid);
}

static void test_sftp_file_as_parent()
{
   Dirs d;
   set_sftp_program("tree", d.sub("sftp.log"));
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "sftp", sid);
   ScanRun r;
   s_rm(f, sid, r, "clean", false, true, 0, "mv/m1/m1");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_chmod(f, sid, r, "clean", "700", "mv/m1/m1");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_rm(f, sid, r, "clean/c1", true, false, 0, "mv/m1/m1");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_mmv(f, sid, r, "clean/c1", "dest", false, "mv/m1/m1");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   MutCall c = m_chmod(f, sid, "mv/m1/m1", "700");
   CHECK(c.failed_with(LFTP_API_ERR_NOT_FOUND) && c.op.items_ok == 0);
   c = m_mv(f, sid, "clean/c1", "mv/m1/new");
   CHECK(c.failed_with(LFTP_API_ERR_NOT_FOUND) && c.op.items_ok == 0);
   static const char *const changing[] = { "REMOVE ", "RMDIR ", "RENAME ", "SETSTAT " };
   for(size_t i = 0; i < sizeof(changing) / sizeof(changing[0]); i++)
      CHECK(count_lines(d.sub("sftp.log"), changing[i]) == 0);
   // "dlink" is a link to "keep": a parent all the same
   xstring id;
   CHECK(run_list(f, sid, list_params("", false, true), id).state == LFTP_API_FS_DONE);
   c = m_chmod(f, sid, "dlink/precious", "640");
   CHECK(c.done());
   c = m_mv(f, sid, "clean/c1", "dlink/c1");
   CHECK(c.done());
   s_chmod(f, sid, r, "dlink/precious", "600");
   CHECK_RUN(r, run_done(r, 1));
   s_mmv(f, sid, r, "dlink/c1", "clean");
   CHECK_RUN(r, run_done(r, 1));
   s_rm(f, sid, r, "dlink/precious", true, true);
   CHECK_RUN(r, run_done(r, 1));
   close_session(f, sid);
}

static void test_fish_file_as_parent()
{
   Dirs d;
   fish_change_tree(d);
   assert(symlink("keep", d.sub("fish-root/dlink")) == 0);
   xstring script;
   make_fish_script(d, d.sub("fish-root"), script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "fish", sid);
   ScanRun r;
   struct stat st;
   s_rm(f, sid, r, "tree", false, true, 0, "x1/x1");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   s_mmv(f, sid, r, "tree/a", "keep", false, "x1/x1");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   MutCall c = m_chmod(f, sid, "x1/x1", "700");
   CHECK(c.failed_with(LFTP_API_ERR_NOT_FOUND) && c.op.items_ok == 0);
   CHECK(lstat(d.sub("fish-root/tree/a"), &st) == 0);
   xstring id;
   CHECK(run_list(f, sid, list_params("", false, true), id).state == LFTP_API_FS_DONE);
   c = m_chmod(f, sid, "dlink/precious", "640");
   CHECK(c.done());
   c = m_mv(f, sid, "tree/a", "dlink/a");
   CHECK(c.done());
   s_mmv(f, sid, r, "dlink/a", "tree");
   CHECK_RUN(r, run_done(r, 1));
   s_rm(f, sid, r, "dlink/precious", true, true);
   CHECK_RUN(r, run_done(r, 1));
   CHECK(lstat(d.sub("fish-root/tree/a"), &st) == 0 && lstat(d.sub("fish-root/keep/precious"), &st) != 0);
   close_session(f, sid);
}

// "\~" is a directory named "~" in the working directory, never the home.
static void test_ftp_quoted_tilde()
{
   MockFtpServer srv;
   srv.tree.AddFile("/home/alice/x1", "home");
   srv.tree.AddFile("/home/alice/~/x1", "literal");
   srv.tree.AddFile("/home/alice/~bob/x1", "bob");
   srv.tree.AddDir("/home/alice/dest");
   RemoteFixture f;
   xstring sid;
   open_alice(f, srv, sid);
   xstring id, paths;
   static const char *const globs[] = { "\\~/x*", "\\~/x1" };
   for(int i = 0; i < 2; i++) {
      CHECK(run_glob(f, sid, globs[i], id).state == LFTP_API_FS_DONE);
      paths_of(fetch_entries(f, id), paths);
      CHECK_EQ(paths, "./~/x1");
   }
   ScanRun r;
   for(int i = 0; i < 2; i++) {
      if(i > 0)
         srv.tree.AddFile("/home/alice/~/x1", "literal");
      s_rm(f, sid, r, globs[i], true, false);
      CHECK_RUN(r, run_done(r, 1));
      CHECK(exists_in(srv, "/home/alice/x1") && !exists_in(srv, "/home/alice/~/x1"));
      srv.tree.AddFile("/home/alice/~/x1", "literal");
      s_mmv(f, sid, r, globs[i], "dest");
      CHECK_RUN(r, run_done(r, 1));
      CHECK(exists_in(srv, "/home/alice/x1") && !exists_in(srv, "/home/alice/~/x1"));
      CHECK(exists_in(srv, "/home/alice/dest/x1"));
      srv.tree.Remove("/home/alice/dest/x1");
   }
   s_rm(f, sid, r, "\\~bob/x*", true, false);
   CHECK_RUN(r, run_done(r, 1));
   CHECK(!exists_in(srv, "/home/alice/~bob/x1") && exists_in(srv, "/home/alice/x1"));
   // every other quoting is checked as it reads, too
   srv.log.set("");
   static const char *const refused[] = { "\\.\\./x*", "a/\\.\\./x*", "bm\\:x/*", "bm\\:x" };
   for(size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
      s_rm(f, sid, r, refused[i], true, false);
      CHECK_RUN(r, !r.st.ok() && r.st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      s_mmv(f, sid, r, refused[i], "dest");
      CHECK_RUN(r, !r.st.ok() && r.st.code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   lftp_api_fs_glob_params_t gp;
   memset(&gp, 0, sizeof(gp));
   gp.pattern = "bm\\:x/*";
   ApiFsOperation started;
   CHECK(f.fs.StartGlob(sid, gp, &started).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(!ftp_changed(srv));
   // unquoted, "~" is the home as before
   s_rm(f, sid, r, "~/x*", true, false);
   CHECK_RUN(r, run_done(r, 1));
   CHECK(!exists_in(srv, "/home/alice/x1"));
   close_session(f, sid);
}

// A directory whose name starts with "~" is entered by that name: a server reads "CWD ~" as the home
// directory, and "CWD ~bob" as bob's.
static void test_ftp_directories_named_tilde()
{
   MockFtpServer srv;
   static const char *const kept[] = { "/home/alice/x1", "/home/bob/x1" };
   for(int i = 0; i < 2; i++)
      srv.tree.AddFile(kept[i], "home");
   srv.tree.AddFile("/home/alice/work/~/x1", "literal");
   srv.tree.AddFile("/home/alice/work/tree/~/x1", "literal");
   srv.tree.AddFile("/home/alice/work/tree/~bob/x1", "literal");
   srv.tree.AddFile("/home/alice/work/tree/sub/~/x1", "literal");
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid;
   ftp_url(srv, "alice", "goodpass", url);
   url.append("work/");
   open_session(f, url, sid);
   ScanRun r;
   s_chmod(f, sid, r, "tree", "700");
   CHECK_RUN(r, run_done(r, 8));
   CHECK(srv.tree.Find("/home/alice/x1")->mode != 0700 && srv.tree.Find("/home/bob/x1")->mode != 0700);
   s_rm(f, sid, r, "tree", false, true);
   CHECK_RUN(r, run_done(r, 8));
   CHECK(exists_in(srv, kept[0]) && exists_in(srv, kept[1]) && !exists_in(srv, "/home/alice/work/tree"));
   MutCall c = m_rm(f, sid, "./~/x1");
   CHECK(c.done());
   CHECK(exists_in(srv, kept[0]) && !exists_in(srv, "/home/alice/work/~/x1"));
   // "~bob" at the start of a path is still bob's home
   srv.tree.AddFile("/home/bob/only_bob", "b");
   xstring id, paths;
   CHECK(run_list(f, sid, list_params("~bob"), id).state == LFTP_API_FS_DONE);
   CHECK(find_entry(fetch_entries(f, id), "only_bob") != 0);
   close_session(f, sid);
   // the path of a session's URL: its first "~bob" is a home, a later "~" is a name
   static const char *const paths_of_url[] = { "~bob/", "work/~/", "~/work/~/" };
   for(int i = 0; i < 3; i++) {
      if(i > 0)
         srv.tree.AddFile("/home/alice/work/~/only_literal", "l");
      ftp_url(srv, "alice", "goodpass", url);
      url.append(paths_of_url[i]);
      srv.log.set("");
      open_session(f, url, sid);
      c = m_rm(f, sid, i == 0 ? "only_bob" : "only_literal");
      CHECK(c.done());
      CHECK(!exists_in(srv, i == 0 ? "/home/bob/only_bob" : "/home/alice/work/~/only_literal"));
      CHECK(exists_in(srv, kept[0]) && exists_in(srv, kept[1]));
      close_session(f, sid);
   }
}

// A directory that core keeps as a URL (the command line's "open ftp://...") is entered component by
// component of that URL: the same rule holds there.
static void test_ftp_url_cwd_names_tilde()
{
   static const struct {
      const char *path, *url_path, *removed;
   } cases[] = {
      { "~/work/~", "work/~", "/home/alice/work/~/gone" },
      { "~bob", "~bob", "/home/bob/gone" },
   };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      MockFtpServer srv;
      srv.tree.AddFile("/home/alice/gone", "home");
      srv.tree.AddFile(cases[i].removed, "x");
      char port[16];
      (void)snprintf(port, sizeof(port), "%d", srv.Port());
      SMTaskRef<FileAccess> fa(FileAccess::New("ftp", "127.0.0.1", port));
      fa->Login("alice", "goodpass");
      xstring url;
      url.setf("ftp://127.0.0.1:%s/%s", port, cases[i].url_path);
      fa->SetCwd(FileAccess::Path(cases[i].path, false, url));
      fa->Remove("gone");
      for(int k = 0; k < PUMP_LIMIT && fa->Done() == FileAccess::IN_PROGRESS; k++) {
         srv.Step();
         SMTask::Schedule();
         usleep(300);
      }
      CHECK(fa->Done() == FileAccess::OK);
      CHECK(!exists_in(srv, cases[i].removed) && exists_in(srv, "/home/alice/gone"));
      fa->Close();
   }
}

static void test_sftp_directories_named_tilde()
{
   Dirs d;
   set_sftp_program("tilde", d.sub("sftp.log"));
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "sftp", sid);
   ScanRun r;
   s_rm(f, sid, r, "\\~/x*", true, false);
   CHECK_RUN(r, run_done(r, 1));
   s_rm(f, sid, r, "tree", false, true);
   CHECK_RUN(r, run_done(r, 5));
   CHECK(count_lines(d.sub("sftp.log"), "REMOVE /home/test/x1") == 0);
   CHECK(count_lines(d.sub("sftp.log"), "REMOVE ") == 3);
   close_session(f, sid);
}

static void test_fish_directories_named_tilde()
{
   Dirs d;
   assert(mkdir(d.sub("fish-root"), 0700) == 0);
   write_file(d.sub("fish-root/x1"), "home");
   assert(mkdir(d.sub("fish-root/~"), 0700) == 0);
   write_file(d.sub("fish-root/~/x1"), "literal");
   assert(mkdir(d.sub("fish-root/tree"), 0700) == 0);
   assert(mkdir(d.sub("fish-root/tree/~"), 0700) == 0);
   write_file(d.sub("fish-root/tree/~/x1"), "literal");
   xstring script;
   make_fish_script(d, d.sub("fish-root"), script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "fish", sid);
   ScanRun r;
   struct stat st;
   s_rm(f, sid, r, "\\~/x*", true, false);
   CHECK_RUN(r, run_done(r, 1));
   CHECK(lstat(d.sub("fish-root/x1"), &st) == 0 && lstat(d.sub("fish-root/~/x1"), &st) != 0);
   s_rm(f, sid, r, "tree", false, true);
   CHECK_RUN(r, run_done(r, 3));
   CHECK(lstat(d.sub("fish-root/x1"), &st) == 0 && lstat(d.sub("fish-root/tree"), &st) != 0);
   close_session(f, sid);
}

// An index shows a redirect as a plain name: mmv asks the server before a MOVE.
static void test_http_mmv_redirect()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/t/a", "a");
   srv.tree.AddFile("/pub/m/lcoll/k", "k");
   srv.ListWithoutSlash("/pub/m/lcoll");
   srv.tree.AddFile("/pub/m/ldir/k", "k");
   srv.tree.AddFile("/pub/m/lfile", "f");
   srv.tree.AddFile("/pub/m/lforeign", "listed as a file");
   srv.AddRedirect("/pub/m/lforeign", 302, "http://other.test/x");
   srv.tree.AddFile("/pub/m/lgone", "listed, and not there when asked");
   srv.Fail("/pub/m/lgone", 404);
   srv.tree.AddFile("/pub/m/lown", "listed as a file");
   srv.AddRedirect("/pub/m/lown", 302, "/pub/t/a");
   srv.tree.AddDir("/pub/dest");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   ScanRun r;
   // the parent of a named path is a file
   s_rm(f, sid, r, "t", false, true, 0, "t/a/a");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_NOT_FOUND, 0, 0));
   CHECK(!srv.Saw("DELETE "));
   s_mmv(f, sid, r, "m/l*", "dest");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_INVALID_ARGUMENT, 3, 3));
   CHECK(has_error(r, "m/lforeign", LFTP_API_ERR_INVALID_ARGUMENT)
         && has_error(r, "m/lown", LFTP_API_ERR_INVALID_ARGUMENT) && has_error(r, "m/lgone", LFTP_API_ERR_NOT_FOUND));
   CHECK(!srv.Saw("MOVE /pub/m/lown") && !srv.Saw("MOVE /pub/m/lforeign") && !srv.Saw("MOVE /pub/m/lgone"));
   CHECK(srv.tree.Has("/pub/m/lown") && srv.tree.Has("/pub/t/a"));
   // collections are moved whole
   CHECK(srv.tree.Has("/pub/dest/lfile") && srv.tree.Has("/pub/dest/lcoll") && srv.tree.Has("/pub/dest/ldir"));
   close_session(f, sid);
}

// Only a redirect is called one. Another refusal of the question that goes before a
// change, or a lost connection (how 0: 403, 1: 405, 2: lost), is reported as the server's
// error, and nothing is changed.
static void http_refused_look_case(int how, const char *path, int which)
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a.txt", "a");
   srv.tree.AddFile("/pub/b.txt", "b");
   srv.tree.AddDir("/pub/docs");
   srv.ListWithoutSlash("/pub/docs");
   srv.tree.AddFile("/pub/m/x", "x");
   srv.tree.AddFile("/pub/dest/x", "old");
   srv.tree.AddDir("/pub/other");
   if(how == 2)
      srv.LoseConnection(path);
   else
      srv.Fail(path, how ? 405 : 403);
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   MutCall c;
   ScanRun r;
   const char *message = 0;
   switch(which) {
   case 0:
      c = m_rm(f, sid, "a.txt");
      break;
   case 1:
      s_mmv(f, sid, r, "m/x*", "dest", true);   // the target is asked about
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 1));
      message = S(r.op.error_message);
      break;
   case 2:
      c = m_mv(f, sid, "b.txt", "a.txt", true);
      break;
   case 3:
      c = m_mkdir(f, sid, "docs/new", true);
      break;
   case 4:
   default:
      s_mmv(f, sid, r, "m/x*", "other");
      CHECK_RUN(r, run_failed(r, LFTP_API_ERR_REMOTE_PROTOCOL, 0, 1));
      message = S(r.op.error_message);
      break;
   }
   if(which == 0 || which == 2 || which == 3) {
      CHECK_CALL(path, c, c.failed_with(LFTP_API_ERR_REMOTE_PROTOCOL));
      message = S(c.op.error_message);
   }
   CHECK(!strstr(message, "redirect"));
   if(how < 2)
      CHECK(strstr(message, how ? "405" : "403") != 0);
   CHECK(!srv.Saw("DELETE ") && !srv.Saw("MOVE ") && !srv.Saw("MKCOL "));
   close_session(f, sid);
}

static void test_http_change_reports_server_error()
{
   // a lost connection is not waited for
   assert(ResMgr::Set("net:reconnect-interval-base", 0, "0") == 0);
   for(int how = 0; how < 3; how++) {
      http_refused_look_case(how, "/pub/a.txt", 0);
      http_refused_look_case(how, "/pub/dest/x", 1);
      http_refused_look_case(how, "/pub/a.txt", 2);
      http_refused_look_case(how, "/pub/docs", 3);
      http_refused_look_case(how, "/pub/m/x", 4);
   }
   assert(ResMgr::Set("net:reconnect-interval-base", 0, static_cast<const char *>(0)) == 0);
}

// rm -r does not walk a collection that the index shows as a file, and says so; without
// recursive the old reason stands.
static void test_http_rm_unlisted_collection_message()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/tree/coll/k", "k");
   srv.ListWithoutSlash("/pub/tree/coll");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   ScanRun r;
   static const char *const paths[] = { "tree/coll", "tree" };
   for(size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
      s_rm(f, sid, r, paths[i], false, true);
      CHECK_RUN(r, r.op.state == LFTP_API_FS_FAILED && has_error(r, "tree/coll", LFTP_API_ERR_INVALID_ARGUMENT));
      CHECK(strstr(S(r.op.error_message), "as a file") != 0 && strstr(S(r.op.error_message), "not walked") != 0);
      CHECK(!strstr(S(r.op.error_message), "and recursive"));
   }
   s_rm(f, sid, r, "tree/col*", true, false);
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_INVALID_ARGUMENT, 0, 1));
   CHECK(strstr(S(r.op.error_message), "rm and recursive") != 0);
   CHECK(!srv.Saw("DELETE ") && srv.tree.Has("/pub/tree/coll/k"));
   close_session(f, sid);
}

// ---------------------------------------------------------------------------
// Pause, resume and owned operations
// ---------------------------------------------------------------------------

static void pump_ms(RemoteFixture &f, long ms)
{
   for(const long end = now_ms() + ms; now_ms() < end;)
      pump(f);
}

static ApiFsOperation op_of(RemoteFixture &f, const char *id)
{
   ApiFsOperation op;
   CHECK(f.fs.GetOperation(id, &op).ok());
   return op;
}

// Pumps until the operation has counted `ok` items and `failed` failures.
static void wait_counted(RemoteFixture &f, const char *id, long ok, long failed = 0)
{
   for(int i = 0; i < PUMP_LIMIT; i++) {
      const ApiFsOperation op = op_of(f, id);
      if(op.items_ok == ok && op.items_failed == failed)
         return;
      pump(f);
   }
   fail_wait("the items to be counted");
}

// Still running and paused, with these counts.
static void check_paused(RemoteFixture &f, const char *id, long ok, long failed = 0)
{
   const ApiFsOperation op = op_of(f, id);
   if(op.state != LFTP_API_FS_RUNNING || op.items_ok != ok || op.items_failed != failed)
      (void)fprintf(stderr, "paused: state %d code %d ok %ld failed %ld\n", static_cast<int>(op.state),
                    static_cast<int>(op.error_code), op.items_ok, op.items_failed);
   CHECK(op.state == LFTP_API_FS_RUNNING && op.items_ok == ok && op.items_failed == failed);
   CHECK(f.fs.IsPaused(id));
}

// Still running, with this many items done.
static void check_running_ok(RemoteFixture &f, const char *id, long ok)
{
   const ApiFsOperation op = op_of(f, id);
   CHECK(op.state == LFTP_API_FS_RUNNING && op.items_ok == ok && op.items_failed == 0);
}

// Starts rm of up to four names; `cwd` (0: the session's) is where they are.
static void start_rm_names(RemoteFixture &f, const char *sid, const char *cwd, const char *names, xstring &id,
                           long timeout_ms = 0, bool recursive = false)
{
   xstring copy(names);
   const char *paths[4];
   size_t n = 0;
   for(char *p = strtok(copy.get_non_const(), " "); p && n < 4; p = strtok(0, " "))
      paths[n++] = p;
   lftp_api_fs_rm_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = n;
   p.recursive = recursive ? 1 : 0;
   p.limits.timeout_ms = timeout_ms;
   FileAccess::Path dir;
   FsStartOptions opt;
   if(cwd) {
      dir.Set(cwd);
      opt.cwd = &dir;
   }
   ApiFsOperation op;
   const ApiStatus st = f.fs.StartRm(sid, p, &op, &opt);
   if(!st.ok())
      (void)fprintf(stderr, "api-fs-remote: StartRm failed: %d %s\n", static_cast<int>(st.code), S(st.message));
   CHECK(st.ok());
   id.set(S(op.op_id));
}

// A paused rm -r deletes nothing more than the change in flight, however many steps
// run, and goes on after the resume. Paused while it still scans, it deletes nothing.
static void test_pause_ftp_recursive_rm()
{
   MockFtpServer srv;
   change_tree(srv);
   RemoteFixture f;
   xstring sid, id;
   open_alice(f, srv, sid);
   start_rm_names(f, sid, 0, "tree", id, 0, true);
   CHECK(f.fs.PauseOperation(id).ok());
   pump_n(f, 200);
   check_paused(f, id, 0);
   CHECK(srv.Count(" DELE ") == 0 && !ftp_command(srv, "RMD"));

   srv.hold_verb.set("DELE");
   CHECK(f.fs.ResumeOperation(id).ok() && !f.fs.IsPaused(id));
   wait_log(f, srv, " DELE ");
   CHECK(f.fs.PauseOperation(id).ok());
   srv.Release();
   wait_counted(f, id, 1);
   pump_n(f, 200);
   check_paused(f, id, 1);
   CHECK(srv.Count(" DELE ") == 1 && !ftp_command(srv, "RMD"));

   CHECK(f.fs.ResumeOperation(id).ok());
   const ApiFsOperation op = wait_op(f, id);
   CHECK(op.state == LFTP_API_FS_DONE && op.items_ok == 7 && op.items_failed == 0);
   CHECK(srv.Count(" DELE ") == 5 && srv.Count(" RMD ") == 2);
   CHECK(!exists_in(srv, "/home/alice/tree") && exists_in(srv, "/home/alice/keep/precious"));
   close_session(f, sid);
}

// A failure the server reports during the pause is counted, once.
static void test_pause_ftp_failed_change()
{
   MockFtpServer srv;
   ftp_tree(srv);
   RemoteFixture f;
   xstring sid, id;
   open_alice(f, srv, sid);
   srv.hold_verb.set("DELE");
   start_rm_names(f, sid, 0, "nope b.txt", id);
   wait_log(f, srv, " DELE ");
   CHECK(f.fs.PauseOperation(id).ok());
   srv.Release();
   wait_counted(f, id, 0, 1);
   pump_n(f, 200);
   check_paused(f, id, 0, 1);
   xarray_p<ApiFsItemError> &errors = error_scratch();
   CHECK(f.fs.GetItemErrors(id, errors).ok() && errors.count() == 1);
   CHECK(srv.Count(" DELE ") == 1 && exists_in(srv, "/home/alice/b.txt"));
   CHECK(f.fs.ResumeOperation(id).ok());
   const ApiFsOperation op = wait_op(f, id);
   CHECK(op.state == LFTP_API_FS_FAILED && op.items_ok == 1 && op.items_failed == 1);
   CHECK(srv.Count(" DELE ") == 2 && !exists_in(srv, "/home/alice/b.txt"));
   close_session(f, sid);
}

// lftp's own retry settings for the life of this object (the tests otherwise give up at
// the first failure), with a short wait before it connects again.
struct RetryingCore {
   RetryingCore()
   {
      assert(ResMgr::Set("net:max-retries", 0, "1000") == 0);
      assert(ResMgr::Set("net:reconnect-interval-base", 0, "1") == 0);
   }
   ~RetryingCore()
   {
      assert(ResMgr::Set("net:max-retries", 0, "1") == 0);
      assert(ResMgr::Set("net:reconnect-interval-base", 0, static_cast<const char *>(0)) == 0);
   }
};

static void two_dirs(MockFtpServer &srv)
{
   static const char *const names[] = { "a", "b", "c" };
   for(int i = 0; i < 3; i++) {
      xstring path;
      path.setf("/home/alice/one/%s", names[i]);
      srv.tree.AddFile(path, "1");
      path.setf("/home/alice/two/%s", names[i]);
      srv.tree.AddFile(path, "2");
   }
}

// Another session of the same site works while an operation is paused with a change
// in flight. Where the server allows one connection only it has to wait for that
// change; else it gets its own. Nothing is lost, sent twice or sent in the other
// directory.
static void test_pause_ftp_other_session_in_flight()
{
   for(int one = 0; one < 2; one++) {
      MockFtpServer srv;
      two_dirs(srv);
      srv.max_clients = one;
      RetryingCore retrying;
      RemoteFixture f;
      xstring sid, other, ours, theirs;
      open_alice(f, srv, sid);
      open_alice(f, srv, other);
      srv.hold_verb.set("DELE");
      start_rm_names(f, sid, "/home/alice/one", "a b c", ours);
      wait_log(f, srv, " DELE a");
      CHECK(f.fs.PauseOperation(ours).ok());
      srv.hold_verb.set("");   // only the first one is kept back
      start_rm_names(f, other, "/home/alice/two", "a", theirs);
      if(one) {
         for(int i = 0; i < PUMP_LIMIT && srv.refused == 0; i++)
            pump(f);
         pump_n(f, 200);
         CHECK(op_of(f, theirs).state == LFTP_API_FS_RUNNING);
         CHECK(srv.Count(" DELE ") == 1 && srv.accepted == 1 && srv.refused >= 1);
      } else {
         CHECK(wait_op(f, theirs).state == LFTP_API_FS_DONE);
         CHECK(srv.accepted == 2 && !exists_in(srv, "/home/alice/two/a"));
      }
      check_paused(f, ours, 0);
      CHECK(exists_in(srv, "/home/alice/one/a"));
      srv.Release();
      wait_counted(f, ours, 1);
      CHECK(wait_op(f, theirs).state == LFTP_API_FS_DONE);
      pump_n(f, 100);
      check_paused(f, ours, 1);
      CHECK(srv.Count(" DELE ") == 2 && exists_in(srv, "/home/alice/one/b"));
      CHECK(f.fs.ResumeOperation(ours).ok());
      const ApiFsOperation op = wait_op(f, ours);
      CHECK(op.state == LFTP_API_FS_DONE && op.items_ok == 3 && op.items_failed == 0);
      CHECK(srv.Count(" DELE ") == 4);
      CHECK(!exists_in(srv, "/home/alice/one/a") && !exists_in(srv, "/home/alice/one/b")
            && !exists_in(srv, "/home/alice/one/c") && !exists_in(srv, "/home/alice/two/a"));
      CHECK(exists_in(srv, "/home/alice/two/b") && exists_in(srv, "/home/alice/two/c"));
      close_session(f, sid);
      close_session(f, other);
   }
}

// Paused between two items the connection is idle and another session takes it (core
// does that with or without a limit). The paused operation gets one again, and both
// keep to their own directory, also while the other one's change is still in flight.
static void test_pause_ftp_other_session_between_items()
{
   for(int one = 0; one < 2; one++) {
      MockFtpServer srv;
      two_dirs(srv);
      srv.max_clients = one;
      RetryingCore retrying;
      RemoteFixture f;
      xstring sid, other, ours, theirs;
      open_alice(f, srv, sid);
      open_alice(f, srv, other);
      srv.hold_verb.set("DELE");
      start_rm_names(f, sid, "/home/alice/one", "a b c", ours);
      wait_log(f, srv, " DELE a");
      CHECK(f.fs.PauseOperation(ours).ok());
      srv.Release();
      wait_counted(f, ours, 1);

      srv.hold_verb.set("DELE b");
      start_rm_names(f, other, "/home/alice/two", "a b", theirs);
      // theirs: ours has not sent its second one
      for(int i = 0; i < PUMP_LIMIT && srv.Count(" DELE ") < 3; i++)
         pump(f);
      CHECK(srv.accepted == 1 && srv.refused == 0);   // the connection was taken over
      check_paused(f, ours, 1);
      CHECK(exists_in(srv, "/home/alice/one/b") && !exists_in(srv, "/home/alice/two/a"));
      srv.hold_verb.set("");   // theirs is still kept back; ours is not
      CHECK(f.fs.ResumeOperation(ours).ok());
      // With one connection ours has to wait for theirs. Else it connects again, which
      // core does net:reconnect-interval-base after its connection was taken.
      if(one) {
         pump_n(f, 100);
         check_running_ok(f, ours, 1);
      } else {
         wait_counted(f, ours, 3);
      }
      srv.Release();
      CHECK(wait_op(f, theirs).state == LFTP_API_FS_DONE);
      const ApiFsOperation op = wait_op(f, ours);
      CHECK(op.state == LFTP_API_FS_DONE && op.items_ok == 3 && op.items_failed == 0);
      CHECK(srv.Count(" DELE ") == 5 && srv.accepted == (one ? 1 : 2));
      CHECK(!exists_in(srv, "/home/alice/one/a") && !exists_in(srv, "/home/alice/one/b")
            && !exists_in(srv, "/home/alice/one/c") && !exists_in(srv, "/home/alice/two/a")
            && !exists_in(srv, "/home/alice/two/b"));
      CHECK(exists_in(srv, "/home/alice/two/c"));
      close_session(f, sid);
      close_session(f, other);
   }
}

// The server closes the idle connection of a paused rm between two items, and the
// client has seen that or not at the resume. It connects again and sends each of the
// others once, in the directory of the operation.
static void test_pause_ftp_idle_connection_closed()
{
   for(int seen = 0; seen < 2; seen++) {
      MockFtpServer srv;
      two_dirs(srv);
      // what a DELE sent in the session's directory would hit
      srv.tree.AddFile("/home/alice/b", "home");
      srv.tree.AddFile("/home/alice/c", "home");
      RetryingCore retrying;
      RemoteFixture f;
      xstring sid, id;
      open_alice(f, srv, sid);
      srv.hold_verb.set("DELE");
      start_rm_names(f, sid, "/home/alice/one", "a b c", id);
      wait_log(f, srv, " DELE a");
      CHECK(f.fs.PauseOperation(id).ok());
      srv.Release();
      wait_counted(f, id, 1);
      srv.DropAll();
      if(seen)
         pump_n(f, 200);
      check_paused(f, id, 1);
      CHECK(srv.accepted == 1 && srv.Count(" DELE ") == 1);
      CHECK(f.fs.ResumeOperation(id).ok());
      const ApiFsOperation op = wait_op(f, id);
      CHECK(op.state == LFTP_API_FS_DONE && op.items_ok == 3 && op.items_failed == 0);
      CHECK(srv.accepted == 2 && srv.Count(" DELE ") == 3);
      CHECK(srv.Count(" DELE a") == 1 && srv.Count(" DELE b") == 1 && srv.Count(" DELE c") == 1);
      CHECK(!exists_in(srv, "/home/alice/one/a") && !exists_in(srv, "/home/alice/one/b")
            && !exists_in(srv, "/home/alice/one/c"));
      CHECK(exists_in(srv, "/home/alice/b") && exists_in(srv, "/home/alice/c")
            && exists_in(srv, "/home/alice/two/b") && exists_in(srv, "/home/alice/two/c"));
      close_session(f, sid);
   }
}

// The clock runs while a request is in flight and stands while nothing is: a pause
// longer than the time limit does not end an idle operation, and after the resume
// it has what was left when the answer came.
static void test_pause_ftp_clock()
{
   static const long limit_ms = 1500, in_flight_ms = 500;
   MockFtpServer srv;
   ftp_tree(srv);
   RemoteFixture f;
   xstring sid, id;
   open_alice(f, srv, sid);
   CHECK(f.fs.NextDeadlineMs() == -1);
   srv.hold_verb.set("DELE");
   const long t0 = now_ms();
   start_rm_names(f, sid, 0, "a.txt b.txt", id, limit_ms);
   const long long deadline = f.fs.NextDeadlineMs();
   CHECK(deadline >= t0 + limit_ms && deadline <= now_ms() + limit_ms);
   wait_log(f, srv, " DELE ");
   CHECK(f.fs.PauseOperation(id).ok());
   CHECK(f.fs.NextDeadlineMs() == deadline);   // in flight: it counts
   pump_ms(f, in_flight_ms);
   check_paused(f, id, 0);
   CHECK(f.fs.NextDeadlineMs() == deadline);
   // the answer comes, and the operation is seen to be idle, between these two
   const long long before_idle = fs_monotonic_ms();
   srv.Release();
   wait_counted(f, id, 1);
   const long long after_idle = fs_monotonic_ms();
   pump_ms(f, limit_ms + 200);
   check_paused(f, id, 1);
   CHECK(f.fs.NextDeadlineMs() == -1);   // idle: it does not

   srv.stall_verb.set("DELE");
   const long long before_resume = fs_monotonic_ms();
   CHECK(f.fs.ResumeOperation(id).ok());
   const long long after_resume = fs_monotonic_ms();
   // what was left when it became idle, whatever the scheduler did between the calls
   const long long resumed_deadline = f.fs.NextDeadlineMs();
   CHECK(resumed_deadline - after_resume <= deadline - before_idle);
   CHECK(resumed_deadline - before_resume >= deadline - after_idle);
   const ApiFsOperation op = wait_op(f, id);
   CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT && op.items_ok == 1);
   CHECK(!f.fs.IsPaused(id) && f.fs.NextDeadlineMs() == -1);
   close_session(f, sid);
}

// The connection drops while the change of a paused operation is in flight: core goes
// on trying, so the time limit still ends it.
static void test_pause_ftp_dropped_connection()
{
   MockFtpServer srv;
   ftp_tree(srv);
   RetryingCore retrying;
   RemoteFixture f;
   xstring sid, id;
   open_alice(f, srv, sid);
   srv.stall_verb.set("DELE");
   start_rm_names(f, sid, 0, "a.txt b.txt", id, 2500);
   wait_log(f, srv, " DELE ");
   CHECK(f.fs.PauseOperation(id).ok());
   srv.DropAll();
   const ApiFsOperation op = wait_op(f, id);
   CHECK(srv.accepted == 2 && srv.Count(" DELE ") == 2);   // sent again, and only that one
   CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT && op.items_ok == 0);
   CHECK(!f.fs.IsPaused(id));
   CHECK(f.fs.ResumeOperation(id).code == LFTP_API_ERR_CONFLICT);
   CHECK(f.fs.PauseOperation(id).code == LFTP_API_ERR_CONFLICT);
   close_session(f, sid);
}

// Close of the session, destruction of the service, cancel by a caller and by the
// owner (how 0 to 3) of a paused rm -r, with and without a change in flight.
static void pause_lifecycle_case(int how, bool in_flight)
{
   MockFtpServer srv;
   change_tree(srv);
   const int pooled = pool_count();
   RemoteFixture *f = new RemoteFixture;
   xstring sid, id;
   open_alice(*f, srv, sid);
   srv.hold_verb.set("DELE");
   lftp_api_fs_rm_params_t p;
   memset(&p, 0, sizeof(p));
   const char *paths[1] = { "tree" };
   p.paths = paths;
   p.path_count = 1;
   p.recursive = 1;
   FsStartOptions opt;
   opt.owned = how == 3 || how == 0;
   ApiFsOperation op;
   CHECK(f->fs.StartRm(sid, p, &op, &opt).ok());
   id.set(S(op.op_id));
   wait_log(*f, srv, " DELE ");
   CHECK(f->fs.PauseOperation(id).ok());
   if(!in_flight) {
      srv.Release();
      wait_counted(*f, id, 1);
   }
   pump_n(*f, 30);
   check_paused(*f, id, in_flight ? 0 : 1);
   if(how == 0) {
      close_session(*f, sid);
      CHECK(op_of(*f, id).state == LFTP_API_FS_CANCELLED);
   } else if(how == 2) {
      CHECK(f->fs.CancelOperation(id).ok());
      CHECK(op_of(*f, id).state == LFTP_API_FS_CANCELLED);
   } else if(how == 3) {
      CHECK(f->fs.CancelOwnedOperation(id).ok());
      CHECK(op_of(*f, id).state == LFTP_API_FS_CANCELLED);
   }
   if(how != 1) {
      CHECK(!f->fs.IsPaused(id) && f->fs.ResultBytesInUse() == 0);
      pump_n(*f, 50);
      CHECK(f->fs.IdleWorkerCount() == 0);
      CHECK((how == 3 || how == 0 ? f->fs.ReleaseOwnedOperation(id) : f->fs.ReleaseOperation(id)).ok());
      if(how != 0)
         close_session(*f, sid);
   }
   delete f;
   SMTask::CollectGarbage();
   for(int i = 0; i < 20; i++) {
      srv.Step();
      SMTask::Schedule();
      usleep(300);
   }
   CHECK(srv.Count(" DELE ") == 1 && !ftp_command(srv, "RMD"));
   CHECK(pool_count() == pooled);
}

static void test_pause_ftp_lifecycle()
{
   for(int how = 0; how < 4; how++) {
      pause_lifecycle_case(how, true);
      pause_lifecycle_case(how, false);
   }
}

// A listing that is answered during the pause is idle, though nobody has taken it;
// one that the server never sends times out.
static void test_pause_ftp_listing()
{
   for(int stalled = 0; stalled < 2; stalled++) {
      MockFtpServer srv;
      ftp_tree(srv);
      RemoteFixture f;
      xstring sid, id;
      open_alice(f, srv, sid);
      srv.stall_data = stalled != 0;
      lftp_api_fs_list_params_t p = list_params(0);
      p.limits.timeout_ms = 800;
      ApiFsOperation op;
      CHECK(f.fs.StartList(sid, p, &op).ok());
      id.set(S(op.op_id));
      CHECK(f.fs.PauseOperation(id).ok());
      if(stalled) {
         op = wait_op(f, id);
         CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT && op.entry_count == 0);
      } else {
         pump_ms(f, 1200);
         check_paused(f, id, 0);
         CHECK(f.fs.NextDeadlineMs() == -1 && op_of(f, id).entry_count == 0);
         CHECK(f.fs.ResumeOperation(id).ok());
         op = wait_op(f, id);
         CHECK(op.state == LFTP_API_FS_DONE && op.entry_count == 5);
      }
      close_session(f, sid);
   }
}

static void big_file(MockFtpServer &srv, xstring &bytes)
{
   mock_pattern(bytes, static_cast<size_t>(3) * 1024 * 1024);
   srv.tree.AddFile("/home/alice/huge.dat")->content.set(bytes);
}

static lftp_api_fs_cat_params_t huge_cat()
{
   lftp_api_fs_cat_params_t p = cat_params("huge.dat", 0, 4LL * 1024 * 1024);
   p.timeout_ms = 1500;
   return p;
}

// A paused cat takes no more than core's buffer holds, and then stands idle. Without
// any data it is in flight and times out.
static void test_pause_ftp_cat()
{
   for(int stalled = 0; stalled < 2; stalled++) {
      MockFtpServer srv;
      xstring bytes, got, sid, id;
      big_file(srv, bytes);
      RemoteFixture f;
      open_alice(f, srv, sid);
      srv.stall_data = stalled != 0;
      ApiFsOperation op;
      CHECK(f.fs.StartCat(sid, huge_cat(), &op).ok());
      id.set(S(op.op_id));
      CHECK(f.fs.PauseOperation(id).ok());
      if(stalled) {
         op = wait_op(f, id);
         CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT);
      } else {
         pump_ms(f, 2000);
         check_paused(f, id, 0);
         CHECK(f.fs.NextDeadlineMs() == -1 && op_of(f, id).byte_count == 0);
         CHECK(f.fs.ResumeOperation(id).ok());
         op = wait_op(f, id);
         CHECK(op.state == LFTP_API_FS_DONE);
         cat_bytes(f, id, got);
         CHECK(same_bytes(got, bytes));
      }
      close_session(f, sid);
   }
}

// A paused cat whose buffer is full holds a suspended connection: cancel and the
// release of the session end it like any other.
static void test_pause_ftp_cat_cancelled()
{
   for(int close = 0; close < 2; close++) {
      MockFtpServer srv;
      xstring bytes, sid, id;
      big_file(srv, bytes);
      const int pooled = pool_count();
      {
         RemoteFixture f;
         open_alice(f, srv, sid);
         ApiFsOperation op;
         CHECK(f.fs.StartCat(sid, huge_cat(), &op).ok());
         id.set(S(op.op_id));
         CHECK(f.fs.PauseOperation(id).ok());
         for(int i = 0; i < PUMP_LIMIT && f.fs.NextDeadlineMs() != -1; i++)
            pump(f);
         check_paused(f, id, 0);
         if(close)
            close_session(f, sid);
         else
            CHECK(f.fs.CancelOperation(id).ok());
         CHECK(op_of(f, id).state == LFTP_API_FS_CANCELLED && !f.fs.IsPaused(id));
         pump_n(f, 50);
         CHECK(f.fs.IdleWorkerCount() == 0);
         CHECK(f.fs.ReleaseOperation(id).ok() && f.fs.ResultBytesInUse() == 0);
         if(!close)
            close_session(f, sid);
      }
      SMTask::CollectGarbage();
      for(int i = 0; i < 30; i++) {
         srv.Step();
         usleep(300);
      }
      CHECK(srv.OpenClients() == 0 && pool_count() == pooled);
   }
}

// Where the server allows one connection only, another session takes the one of a
// paused cat in the middle of the transfer. The cat goes on where it was.
static void test_pause_ftp_cat_taken_over()
{
   MockFtpServer srv;
   xstring bytes, got, sid, other, id, theirs;
   big_file(srv, bytes);
   two_dirs(srv);
   srv.max_clients = 1;
   RetryingCore retrying;
   {
      RemoteFixture f;
      open_alice(f, srv, sid);
      open_alice(f, srv, other);
      ApiFsOperation op;
      lftp_api_fs_cat_params_t p = huge_cat();
      p.timeout_ms = 60000;   // the time limit is not the subject here
      CHECK(f.fs.StartCat(sid, p, &op).ok());
      id.set(S(op.op_id));
      for(int i = 0; i < PUMP_LIMIT && op_of(f, id).byte_count == 0; i++)
         pump(f);
      const long long held = op_of(f, id).byte_count;
      CHECK(held > 0 && held < static_cast<long long>(bytes.length()));
      CHECK(f.fs.PauseOperation(id).ok());
      const long long in_use = f.fs.ResultBytesInUse();
      CHECK(in_use > 0);
      // the buffer fills, and the connection is suspended
      for(int i = 0; i < PUMP_LIMIT && f.fs.NextDeadlineMs() != -1; i++)
         pump(f);
      CHECK(f.fs.NextDeadlineMs() == -1);   // the clock stands
      pump_n(f, 100);
      check_paused(f, id, 0);
      CHECK(f.fs.ResultBytesInUse() == in_use);
      start_rm_names(f, other, "/home/alice/two", "a", theirs);
      CHECK(wait_op(f, theirs).state == LFTP_API_FS_DONE);
      CHECK(!exists_in(srv, "/home/alice/two/a") && exists_in(srv, "/home/alice/one/a"));
      CHECK(f.fs.ResumeOperation(id).ok());
      CHECK(wait_op(f, id).state == LFTP_API_FS_DONE);
      cat_bytes(f, id, got);
      CHECK(same_bytes(got, bytes));
      CHECK(srv.Saw("REST ") && srv.Count(" RETR ") == 2);
      close_session(f, sid);
      close_session(f, other);
   }
}

// HTTP has no mkdir -p of its own: the parts are made one by one, and a pause falls
// between any two of them.
static void test_pause_http_mkdir_parents()
{
   MockHttpServer srv;
   srv.tree.AddDir("/pub/sub");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid, id;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   const char *paths[1] = { "x/y/z" };
   ApiFsOperation op;
   srv.HoldMethod("MKCOL ");   // each answer waits until the operation is paused
   CHECK(f.fs.StartMkdir(sid, paths_params(paths, 1, true), &op).ok());
   id.set(S(op.op_id));
   static const char *const made[] = { "/pub/x", "/pub/x/y", "/pub/x/y/z" };
   for(int i = 0; i < 3; i++) {
      for(int n = 0; n < PUMP_LIMIT && srv.Count("MKCOL ") <= i; n++)
         pump(f);
      CHECK(f.fs.PauseOperation(id).ok());
      srv.Release();
      pump_n(f, 100);
      check_paused(f, id, i == 2 ? 1 : 0);
      CHECK(srv.Count("MKCOL ") == i + 1 && srv.tree.IsDir(made[i]));
      srv.HoldMethod("MKCOL ");
      CHECK(f.fs.ResumeOperation(id).ok());
   }
   op = wait_op(f, id);
   CHECK(op.state == LFTP_API_FS_DONE && op.items_ok == 1 && srv.Count("MKCOL ") == 3);

   // a MKCOL that is refused: the look at what is there waits for the resume too
   paths[0] = "sub";
   CHECK(f.fs.StartMkdir(sid, paths_params(paths, 1, false), &op).ok());
   id.set(S(op.op_id));
   for(int n = 0; n < PUMP_LIMIT && srv.Count("MKCOL ") <= 3; n++)
      pump(f);
   CHECK(f.fs.PauseOperation(id).ok());
   const size_t asked = srv.log.length();
   srv.Release();
   pump_n(f, 100);
   check_paused(f, id, 0);
   CHECK(srv.log.length() == asked);
   CHECK(f.fs.ResumeOperation(id).ok());
   op = wait_op(f, id);
   CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_CONFLICT && op.items_failed == 1);
   close_session(f, sid);
}

// SFTP and FISH (how: 0 and 1): the change in flight is taken, the next one waits.
static void test_pause_sftp_rm()
{
   Dirs d;
   set_sftp_program("holdremove", d.sub("sftp.log"));
   RemoteFixture f;
   xstring sid, id, release;
   open_mock_verified(f, "sftp", sid);
   start_rm_names(f, sid, 0, "clean", id, 0, true);
   wait_sftp_log(f, d.sub("sftp.log"), "REMOVE ");
   CHECK(f.fs.PauseOperation(id).ok());
   pump_n(f, 50);
   check_paused(f, id, 0);
   CHECK(f.fs.NextDeadlineMs() != -1);
   release.set(d.sub("sftp.log.release"));
   write_file(release, "");
   wait_counted(f, id, 1);
   pump_n(f, 200);
   check_paused(f, id, 1);
   CHECK(count_lines(d.sub("sftp.log"), "REMOVE ") == 1);
   CHECK(f.fs.NextDeadlineMs() == -1);
   CHECK(f.fs.ResumeOperation(id).ok());
   const ApiFsOperation op = wait_op(f, id);
   CHECK(op.state == LFTP_API_FS_DONE && op.items_ok == 4 && op.items_failed == 0);
   close_session(f, sid);
}

static void test_pause_sftp_stalled()
{
   Dirs d;
   set_sftp_program("stallremove", d.sub("sftp.log"));
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "sftp", sid);
   start_rm_names(f, sid, 0, "clean", id, 2000, true);
   wait_sftp_log(f, d.sub("sftp.log"), "REMOVE ");
   CHECK(f.fs.PauseOperation(id).ok());
   const ApiFsOperation op = wait_op(f, id);
   CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT && op.items_ok == 0);
   CHECK(count_lines(d.sub("sftp.log"), "REMOVE ") == 1);
   close_session(f, sid);
}

static void test_pause_fish_rm()
{
   Dirs d;
   fish_change_tree(d);
   xstring script, marker, release, rm_body, rm_path;
   marker.set(d.sub("rm-ran"));
   release.set(d.sub("rm-release"));
   make_fish_script_with_ls(d, d.sub("fish-root"), "#!/bin/sh\nexec /bin/ls \"$@\"\n", script);
   // an rm that waits for the test: its marker says that the change is in flight. The
   // wait is bounded so that the shell cannot outlive a failed test.
   rm_body.setf("#!/bin/sh\n: > '%s'\nn=0\nwhile [ ! -e '%s' ] && [ $n -lt 1500 ]; do sleep 0.02; n=$((n+1)); done\n"
                "exec /bin/rm \"$@\"\n", marker.get(), release.get());
   rm_path.set(d.sub("fake-bin/rm"));
   write_file(rm_path, rm_body);
   assert(chmod(rm_path, 0700) == 0);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid, id;
   open_mock_verified(f, "fish", sid);
   start_rm_names(f, sid, 0, "x1 tree/a", id);
   for(int i = 0; i < PUMP_LIMIT && access(marker, F_OK) != 0; i++)
      pump(f);
   CHECK(access(marker, F_OK) == 0);
   CHECK(f.fs.PauseOperation(id).ok());
   pump_n(f, 50);
   check_paused(f, id, 0);
   CHECK(f.fs.NextDeadlineMs() != -1);
   write_file(release, "");
   wait_counted(f, id, 1);
   pump_n(f, 100);
   check_paused(f, id, 1);
   CHECK(f.fs.NextDeadlineMs() == -1);
   struct stat st;
   CHECK(lstat(d.sub("fish-root/x1"), &st) != 0 && lstat(d.sub("fish-root/tree/a"), &st) == 0);
   CHECK(f.fs.ResumeOperation(id).ok());
   const ApiFsOperation op = wait_op(f, id);
   CHECK(op.state == LFTP_API_FS_DONE && op.items_ok == 2);
   CHECK(lstat(d.sub("fish-root/tree/a"), &st) != 0);
   close_session(f, sid);
}

static const char *g_only = 0;
#define RUN(t) \
   do { \
      if(!g_only || !strcmp(g_only, #t)) \
         t(); \
   } while(0)

// A server reads a leading "~" or "~bob" of any argument as a home directory. An entry of such
// a name, given by an absolute path below the session's directory, must never be sent bare:
// core shortens such a path to what follows the directory.
enum TildeOp {
   TILDE_MV_SOURCE,
   TILDE_MV_SOURCE_BELOW,
   TILDE_MV_TARGET,
   TILDE_MMV,
   TILDE_LN_SOURCE,
   TILDE_LN_PATH,
   TILDE_MKDIR,
   TILDE_MKDIR_PARENTS,
   TILDE_MKDIR_EXISTING,
   TILDE_RM,
   TILDE_RM_TREE,
   TILDE_CHMOD,
   TILDE_CHMOD_TREE,
   TILDE_CAT,
   TILDE_LIST,
   TILDE_FIND,
   TILDE_OPS
};

// The session starts in `url_path`, and `dir` is that directory without its trailing slash.
static void check_ftp_bare_tilde(TildeOp op, const char *url_path, const char *dir, const char *name)
{
   MockFtpServer srv;
   srv.tree.AddFile("/home/alice/lit", "home");
   srv.tree.AddFile("/home/bob/lit", "home");
   srv.tree.AddFile("/arch/src", "source");
   xstring work, entry, below, sent;
   work.set(dir);
   entry.setf("%s/%s", dir, name);
   below.setf("%s/lit", entry.get());
   if(op == TILDE_MV_SOURCE || op == TILDE_MV_SOURCE_BELOW || op == TILDE_MMV || op == TILDE_MKDIR_EXISTING
      || op == TILDE_RM_TREE || op == TILDE_CHMOD_TREE || op == TILDE_LIST || op == TILDE_FIND)
      srv.tree.AddFile(below, "literal");
   else if(op == TILDE_LN_SOURCE || op == TILDE_RM || op == TILDE_CHMOD || op == TILDE_CAT)
      srv.tree.AddFile(entry, "literal");
   else if(*dir)
      srv.tree.AddDir(dir);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid, id;
   ftp_url(srv, "alice", "goodpass", url);
   url.append(url_path);
   open_session(f, url, sid);
   srv.log.set("");
   ScanRun r;
   MutCall c;
   switch(op) {
   case TILDE_MV_SOURCE:
      c = m_mv(f, sid, entry, "/arch/got");
      sent.setf(" RNFR %s\n", entry.get());
      CHECK(c.done() && exists_in(srv, "/arch/got/lit") && !exists_in(srv, entry));
      break;
   case TILDE_MV_SOURCE_BELOW:
      c = m_mv(f, sid, below, "/arch/got");
      sent.setf(" RNFR %s\n", below.get());
      CHECK(c.done() && exists_in(srv, "/arch/got") && !exists_in(srv, below));
      CHECK_EQ(srv.tree.Find("/arch/got")->content.get(), "literal");
      break;
   case TILDE_MV_TARGET:
      c = m_mv(f, sid, "/arch/src", entry);
      sent.setf(" RNTO %s\n", entry.get());
      CHECK(c.done() && exists_in(srv, entry) && !exists_in(srv, "/arch/src"));
      break;
   case TILDE_MMV: {
      xstring pattern, moved;
      pattern.setf("%s/%s", dir, !strcmp(url_path, "work/") ? "*" : "~*");
      s_mmv(f, sid, r, pattern, "/arch");
      sent.setf(" RNFR %s\n", entry.get());
      moved.setf("/arch/%s/lit", name);
      CHECK_RUN(r, run_done(r, 1));
      CHECK(exists_in(srv, moved) && !exists_in(srv, entry));
      break;
   }
   case TILDE_LN_SOURCE:
      c = m_ln(f, sid, entry, "/arch/hl", false);
      sent.setf(" SITE LINK %s /arch/hl\n", entry.get());
      CHECK(c.done() && exists_in(srv, "/arch/hl"));
      CHECK_EQ(srv.tree.Find("/arch/hl")->content.get(), "literal");
      break;
   case TILDE_LN_PATH:
      c = m_ln(f, sid, "/arch/src", entry, false);
      // below a session in "/" the source is sent without the "/"
      sent.setf(" SITE LINK %s %s\n", *dir ? "/arch/src" : "arch/src", entry.get());
      CHECK(c.done() && exists_in(srv, entry));
      break;
   case TILDE_MKDIR:
      c = m_mkdir(f, sid, entry);
      sent.setf(" MKD %s\n", entry.get());
      CHECK(c.done() && srv.tree.IsDir(entry));
      break;
   case TILDE_MKDIR_PARENTS: {
      xstring deep;
      deep.setf("%s/p/q", entry.get());
      c = m_mkdir(f, sid, deep, true);
      sent.setf(" MKD %s\n", deep.get());
      CHECK(c.done() && srv.tree.IsDir(deep));
      break;
   }
   case TILDE_MKDIR_EXISTING:
      c = m_mkdir(f, sid, entry, true);
      sent.setf(" MKD %s\n", entry.get());
      CHECK(c.done() && exists_in(srv, below));
      break;
   case TILDE_RM:
      c = m_rm(f, sid, entry);
      sent.setf(" DELE ./%s\n", name);
      CHECK(c.done() && !exists_in(srv, entry));
      break;
   case TILDE_RM_TREE:
      s_rm(f, sid, r, entry, false, true);
      sent.setf(" RMD ./%s\n", name);
      CHECK_RUN(r, run_done(r, 2));
      CHECK(!exists_in(srv, entry));
      break;
   case TILDE_CHMOD:
      c = m_chmod(f, sid, entry, "700");
      sent.setf(" SITE CHMOD 700 ./%s\n", name);
      CHECK(c.done() && srv.tree.Find(entry)->mode == 0700);
      break;
   case TILDE_CHMOD_TREE:
      s_chmod(f, sid, r, entry, "700");
      sent.setf(" SITE CHMOD 700 ./%s\n", name);
      CHECK_RUN(r, run_done(r, 2));
      CHECK(srv.tree.Find(entry)->mode == 0700 && srv.tree.Find(below)->mode == 0700);
      break;
   case TILDE_CAT: {
      xstring text;
      text.set("literal");
      check_cat(f, sid, cat_params(entry), text);
      sent.setf(" RETR ./%s\n", name);
      break;
   }
   case TILDE_LIST:
      CHECK(run_list(f, sid, list_params(entry, false, true), id).state == LFTP_API_FS_DONE);
      sent.setf(" CWD ./%s\n", name);
      CHECK(find_entry(fetch_entries(f, id), "lit") != 0);
      CHECK(fetch_entries(f, id).count() == 1);
      break;
   case TILDE_FIND:
      CHECK(run_find(f, sid, entry, id, 0, true).state == LFTP_API_FS_DONE);
      sent.setf(" CWD ./%s\n", name);
      CHECK(find_entry(fetch_entries(f, id), "lit") != 0);
      CHECK(fetch_entries(f, id).count() <= 2);
      break;
   case TILDE_OPS:
      break;
   }
   // from "/", a directory is entered by its absolute path, which is as good as "./"
   xstring from_root;
   if(!*dir && (op == TILDE_LIST || op == TILDE_FIND))
      from_root.setf(" CWD %s\n", entry.get());
   CHECK(srv.Saw(sent) || (from_root.length() > 0 && srv.Saw(from_root)));
   CHECK(!srv.Saw(" ~"));      // nothing is named by a bare "~"
   CHECK(exists_in(srv, "/home/alice/lit") && exists_in(srv, "/home/bob/lit"));
   CHECK(srv.tree.Find("/home/alice")->mode == 0755 && srv.tree.Find("/home/bob")->mode == 0755);
   close_session(f, sid);
}

static void check_ftp_bare_tilde_everywhere(TildeOp op)
{
   static const struct {
      const char *url_path, *dir;
   } places[] = { { "work/", "/home/alice/work" }, { "%2F", "" }, { "", "/home/alice" } };
   static const char *const names[] = { "~", "~bob" };
   for(size_t p = 0; p < sizeof(places) / sizeof(places[0]); p++) {
      for(size_t n = 0; n < sizeof(names) / sizeof(names[0]); n++)
         check_ftp_bare_tilde(op, places[p].url_path, places[p].dir, names[n]);
   }
}

static void test_ftp_bare_tilde_mv_source()
{
   check_ftp_bare_tilde_everywhere(TILDE_MV_SOURCE);
}

static void test_ftp_bare_tilde_mv_source_below()
{
   check_ftp_bare_tilde_everywhere(TILDE_MV_SOURCE_BELOW);
}

static void test_ftp_bare_tilde_mv_target()
{
   check_ftp_bare_tilde_everywhere(TILDE_MV_TARGET);
}

static void test_ftp_bare_tilde_mmv()
{
   check_ftp_bare_tilde_everywhere(TILDE_MMV);
}

static void test_ftp_bare_tilde_ln_source()
{
   check_ftp_bare_tilde_everywhere(TILDE_LN_SOURCE);
}

static void test_ftp_bare_tilde_ln_path()
{
   check_ftp_bare_tilde_everywhere(TILDE_LN_PATH);
}

static void test_ftp_bare_tilde_mkdir()
{
   check_ftp_bare_tilde_everywhere(TILDE_MKDIR);
}

static void test_ftp_bare_tilde_mkdir_parents()
{
   check_ftp_bare_tilde_everywhere(TILDE_MKDIR_PARENTS);
   check_ftp_bare_tilde_everywhere(TILDE_MKDIR_EXISTING);
}

// These reach the server by entering the directory and naming "./~": pinned.
static void test_ftp_bare_tilde_others()
{
   for(int op = TILDE_RM; op < TILDE_OPS; op++)
      check_ftp_bare_tilde_everywhere(static_cast<TildeOp>(op));
}

// SFTP sends absolute paths as they are. With sftp:use-full-path off it sends a path below the
// home as what follows the home, "~" included: SFTP has no home notation, so that is the
// entry of this name.
static void test_sftp_absolute_tilde_operands()
{
   for(int full = 1; full >= 0; full--) {
      Dirs d;
      set_sftp_program("tilde", d.sub("sftp.log"));
      assert(ResMgr::Set("sftp:use-full-path", 0, full ? "yes" : "no") == 0);
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "sftp", sid);
      MutCall c = m_mv(f, sid, "/home/test/~", "/home/test/moved");
      CHECK_CALL("mv", c, c.done());
      CHECK(count_lines(d.sub("sftp.log"), full ? "RENAME /home/test/~" : "RENAME ~") == 1);
      CHECK(has_entry(f, sid, "moved", "x1") && has_entry(f, sid, ".", "x1"));
      c = m_ln(f, sid, "x1", "/home/test/~", true);
      CHECK_CALL("ln -s", c, c.done());
      c = m_mkdir(f, sid, "/home/test/~bob");
      CHECK_CALL("mkdir", c, c.done());
      CHECK(count_lines(d.sub("sftp.log"), full ? "MKDIR /home/test/~bob" : "MKDIR ~bob") == 1);
      CHECK(has_entry(f, sid, ".", "~") && has_entry(f, sid, ".", "~bob") && has_entry(f, sid, ".", "x1"));
      close_session(f, sid);
   }
   assert(ResMgr::Set("sftp:use-full-path", 0, "yes") == 0);
}

// FISH quotes every name for the shell, with "./" before a leading "~".
static void test_fish_absolute_tilde_operands()
{
   Dirs d;
   xstring root, lit, moved, link, made;
   root.set(d.sub("fish-root"));
   assert(mkdir(root, 0700) == 0);
   lit.setf("%s/~", root.get());
   moved.setf("%s/moved", root.get());
   link.setf("%s/~", root.get());
   made.setf("%s/~bob", root.get());
   write_file(lit, "literal");
   xstring script;
   make_fish_script(d, root, script);
   set_fish_program(script);
   RemoteFixture f;
   xstring sid;
   open_mock_verified(f, "fish", sid);
   struct stat st;
   MutCall c = m_mv(f, sid, lit, moved);
   CHECK_CALL("mv", c, c.done());
   CHECK(lstat(lit, &st) != 0 && lstat(moved, &st) == 0 && S_ISREG(st.st_mode));
   c = m_ln(f, sid, moved, link, false);
   CHECK_CALL("ln", c, c.done());
   CHECK(lstat(link, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 2);
   c = m_mkdir(f, sid, made);
   CHECK_CALL("mkdir", c, c.done());
   CHECK(lstat(made, &st) == 0 && S_ISDIR(st.st_mode));
   close_session(f, sid);
}

static void test_http_absolute_tilde_operands()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/~", "literal");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   MutCall c = m_mv(f, sid, "/pub/~", "/pub/moved");
   CHECK_CALL("mv", c, c.done());
   CHECK(srv.Saw("MOVE /pub/~ ") && srv.tree.Has("/pub/moved") && !srv.tree.Has("/pub/~"));
   c = m_mkdir(f, sid, "/pub/~bob");
   CHECK_CALL("mkdir", c, c.done());
   CHECK(srv.Saw("MKCOL /pub/~bob") && srv.tree.IsDir("/pub/~bob"));
   close_session(f, sid);
}

// ---------------------------------------------------------------------------
// HTTP: an entry named "~" at the root
// ---------------------------------------------------------------------------

// Core once took a leading "/~" for the home, which is the root: it sent "/~" as "/" and
// "/~/x" as "/x". The API refuses every operand that resolves to such a path.
static const char *const TILDE_ROOT_MESSAGE = "an entry named \"~\" at the root cannot be addressed over HTTP";

static void tilde_root_tree(MockHttpServer &srv, bool tilde_is_dir)
{
   srv.tree.AddFile("/keep", "keep");
   srv.tree.AddFile("/pub/x", "x");
   srv.tree.AddFile("/pub/~", "below pub");
   srv.tree.AddFile("/~bob/f", "bob");
   if(tilde_is_dir)
      srv.tree.AddFile("/~/inner", "inner");
   else
      srv.tree.AddFile("/~", "literal");
}

static bool tilde_root_intact(const MockHttpServer &srv, bool tilde_is_dir)
{
   return srv.tree.Has("/keep") && srv.tree.Has("/pub/x") && srv.tree.Has("/pub/~") && srv.tree.Has("/~bob/f")
          && srv.tree.Has(tilde_is_dir ? "/~/inner" : "/~");
}

// True when the server was asked to change anything.
static bool http_changed(const MockHttpServer &srv)
{
   const char *log = srv.log.get();
   return log && (strstr(log, " DELETE ") || strstr(log, " MOVE ") || strstr(log, " MKCOL ") || strstr(log, " PUT "));
}

enum tilde_op_t {
   T_RM, T_RM_R, T_MRM, T_MRM_R, T_MV_FROM, T_MV_TO, T_MMV_FROM, T_MMV_TO, T_MKDIR, T_MKDIR_P, T_CAT, T_LIST,
   T_ITSELF, T_FIND, T_OPS
};
static const char *const tilde_op_names[T_OPS] = {
   "rm", "rm -r", "mrm", "mrm -r", "mv from", "mv to", "mmv source", "mmv dest", "mkdir", "mkdir -p", "cat",
   "list", "list itself", "find"
};

// One operation on the operand: the code it ends with, the refusal's or the first item error's.
static lftp_api_err_t tilde_call(RemoteFixture &f, const char *sid, tilde_op_t op, const char *operand, xstring &message)
{
   MutCall c;
   ScanRun r;
   message.set("");
   xstring below;
   below.setf("%s/sub", operand);
   switch(op) {
   case T_RM: c = m_rm(f, sid, operand); break;
   case T_MV_FROM: c = m_mv(f, sid, operand, "/moved"); break;
   case T_MV_TO: c = m_mv(f, sid, "/keep", operand, true); break;
   case T_MKDIR: c = m_mkdir(f, sid, operand); break;
   case T_MKDIR_P: c = m_mkdir(f, sid, below, true); break;
   case T_RM_R: s_rm(f, sid, r, operand, false, true); break;
   case T_MRM: s_rm(f, sid, r, operand, true, false); break;
   case T_MRM_R: s_rm(f, sid, r, operand, true, true); break;
   case T_MMV_FROM: s_mmv(f, sid, r, operand, "/pub"); break;
   case T_MMV_TO: s_mmv(f, sid, r, "/keep", operand); break;
   default: {
      ApiFsOperation started;
      ApiStatus st;
      if(op == T_CAT) {
         lftp_api_fs_cat_params_t p;
         memset(&p, 0, sizeof(p));
         p.path = operand;
         st = f.fs.StartCat(sid, p, &started);
      } else if(op == T_FIND) {
         lftp_api_fs_find_params_t p;
         memset(&p, 0, sizeof(p));
         p.path = operand;
         st = f.fs.StartFind(sid, p, &started);
      } else {
         st = f.fs.StartList(sid, list_params(operand, op == T_ITSELF, true), &started);
      }
      if(!st.ok()) {
         message.set(S(st.message));
         return st.code;
      }
      xstring id(S(started.op_id));
      const ApiFsOperation done = wait_op(f, id);
      message.set(S(done.error_message));
      assert(f.fs.ReleaseOperation(id).ok());
      return done.error_code;
   }
   }
   if(op == T_RM || op == T_MV_FROM || op == T_MV_TO || op == T_MKDIR || op == T_MKDIR_P) {
      message.set(S(c.ran ? c.op.error_message : c.st.message));
      return c.code();
   }
   message.set(S(r.st.ok() ? r.op.error_message : r.st.message));
   return r.code();
}

// Each operand, with each of the operations, is refused and nothing on the server changes.
// A fresh server each time: a shortened path destroys the tree.
static void tilde_root_refused(const char *cwd, const char *const *operands, const tilde_op_t *ops, int op_count)
{
   for(int dir = 0; dir < 2; dir++) {
      for(int o = 0; operands[o]; o++) {
         for(int i = 0; i < op_count; i++) {
            MockHttpServer srv;
            tilde_root_tree(srv, dir != 0);
            RemoteFixture f;
            f.servers.http = &srv;
            xstring url, sid, message;
            http_url(srv, "", cwd, url);
            open_session(f, url, sid);
            const lftp_api_err_t code = tilde_call(f, sid, ops[i], operands[o], message);
            const bool ok = code == LFTP_API_ERR_INVALID_ARGUMENT && !http_changed(srv)
                            && tilde_root_intact(srv, dir != 0);
            if(!ok)
               (void)fprintf(stderr, "cwd \"%s\", \"~\" %s, %s %s: code %d \"%s\"\n", cwd,
                             dir ? "directory" : "file", tilde_op_names[ops[i]], operands[o], static_cast<int>(code),
                             message.get());
            CHECK(ok);
            close_session(f, sid);
         }
      }
   }
}

// The operands that name the root's "~" from each kind of session directory: the root,
// a directory below it and the default one (the home, which is the root).
static void tilde_root_refused_all(const tilde_op_t *ops, int op_count)
{
   static const char *const root[] = { "/~", "//./~/", "~/~", "/pub/../~", "./~", "pub/../~", 0 };
   static const char *const below[] = { "/~", "../~", "~/~", 0 };
   static const char *const home[] = { "/~", "./~", "~/~", "pub/../~", 0 };
   tilde_root_refused("/", root, ops, op_count);
   tilde_root_refused("/pub/", below, ops, op_count);
   tilde_root_refused("", home, ops, op_count);
}

#define TILDE_ROOT_TEST(name, ...) \
   static void name() \
   { \
      static const tilde_op_t ops[] = { __VA_ARGS__ }; \
      tilde_root_refused_all(ops, static_cast<int>(sizeof(ops) / sizeof(ops[0]))); \
   }

TILDE_ROOT_TEST(test_http_tilde_root_rm, T_RM, T_RM_R, T_MRM, T_MRM_R)
TILDE_ROOT_TEST(test_http_tilde_root_mv, T_MV_FROM, T_MV_TO, T_MMV_FROM, T_MMV_TO)
TILDE_ROOT_TEST(test_http_tilde_root_mkdir, T_MKDIR, T_MKDIR_P)
TILDE_ROOT_TEST(test_http_tilde_root_read, T_CAT, T_LIST, T_ITSELF, T_FIND)

// The refusal names its reason, and nothing at all is sent for a path below "/~".
static void test_http_tilde_root_message()
{
   MockHttpServer srv;
   tilde_root_tree(srv, true);
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid, message;
   http_url(srv, "", "/", url);
   open_session(f, url, sid);
   static const tilde_op_t ops[] = { T_CAT, T_LIST, T_ITSELF, T_FIND, T_MKDIR };
   for(int i = 0; i < static_cast<int>(sizeof(ops) / sizeof(ops[0])); i++) {
      const lftp_api_err_t code = tilde_call(f, sid, ops[i], "/~/inner", message);
      CHECK(code == LFTP_API_ERR_INVALID_ARGUMENT && !strcmp(message, TILDE_ROOT_MESSAGE));
      CHECK(srv.log.length() == 0);
   }
   close_session(f, sid);
}

// A walk or a pattern that finds "~" at the root: an item error, its siblings are processed.
// PROPFIND lists such a name; lftp's parser of an HTML index leaves every "~" name out.
// The root itself is not one of its entries. "~bob" is left out here: it has tests of its own.
static void test_http_tilde_root_walk()
{
   assert(ResMgr::Set("http:use-propfind", 0, "yes") == 0);
   for(int pass = 0; pass < 2; pass++) {
      const char *cwd = pass ? "" : "/";
      for(int dir = 0; dir < 2; dir++) {
         MockHttpServer srv;
         srv.EnablePropfind();
         tilde_root_tree(srv, dir != 0);
         srv.tree.Remove("/~bob/f");
         srv.tree.Remove("/~bob");
         RemoteFixture f;
         f.servers.http = &srv;
         xstring url, sid, id;
         http_url(srv, "", cwd, url);
         open_session(f, url, sid);
         if(dir) {
            const ApiFsOperation found = run_find(f, sid, "/", id);
            xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
            CHECK(find_entry(list, "keep") && find_entry(list, "x") && find_entry(list, "~"));
            CHECK(!find_entry(list, "inner"));
            xarray_p<ApiFsItemError> &errors = error_scratch();
            assert(f.fs.GetItemErrors(id, errors).ok());
            int refused = 0;
            for(int i = 0; i < errors.count(); i++) {
               if(!strcmp(S(errors[i]->path), "/~")) {
                  CHECK(errors[i]->code == LFTP_API_ERR_INVALID_ARGUMENT
                        && !strcmp(S(errors[i]->message), TILDE_ROOT_MESSAGE));
                  refused++;
               }
            }
            CHECK(refused == 1 && found.items_failed == 1 && errors.count() == 1);
         }
         ScanRun r;
         s_rm(f, sid, r, "/*", true, true);
         CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_FAILED && r.op.items_failed == 1);
         CHECK_RUN(r, has_error(r, "/~", LFTP_API_ERR_INVALID_ARGUMENT));
         CHECK(srv.tree.Has(dir ? "/~/inner" : "/~"));
         CHECK(!srv.tree.Has("/keep") && !srv.tree.Has("/pub"));
         CHECK(!srv.Saw("DELETE / ") && !srv.Saw("DELETE /~ ") && !srv.Saw("DELETE /~/"));
         close_session(f, sid);
      }
   }
   // without recursion, the names of the backend's own form ("./~"), and mmv
   for(int which = 0; which < 3; which++) {
      MockHttpServer srv;
      srv.EnablePropfind();
      tilde_root_tree(srv, false);
      srv.tree.Remove("/~bob/f");
      srv.tree.Remove("/~bob");
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid;
      http_url(srv, "", "/", url);
      open_session(f, url, sid);
      ScanRun r;
      if(which == 2)
         s_mmv(f, sid, r, "/*", "/pub");
      else
         s_rm(f, sid, r, which ? "*" : "/*", true, false);
      CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_FAILED && r.op.items_ok >= 1);
      CHECK(has_error(r, which == 1 ? "./~" : "/~", LFTP_API_ERR_INVALID_ARGUMENT));
      CHECK(srv.tree.Has("/~") && srv.tree.Has("/pub/x") && !srv.Saw("DELETE / ") && !srv.Saw("MOVE / ")
            && !srv.Saw("MOVE /~ "));
      CHECK(which == 2 ? srv.tree.Has("/pub/keep") : !srv.tree.Has("/keep"));
      close_session(f, sid);
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
   // the HTML index: whatever it lists, "~" stays and the root is not deleted
   for(int dir = 0; dir < 2; dir++) {
      MockHttpServer srv;
      tilde_root_tree(srv, dir != 0);
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid, id;
      http_url(srv, "", "/", url);
      open_session(f, url, sid);
      const ApiFsOperation listed = run_list(f, sid, list_params("/", false, true), id);
      CHECK(listed.state == LFTP_API_FS_DONE);
      (void)fprintf(stderr, "^html index, \"~\" %s: %s\n", dir ? "directory" : "file",
                    find_entry(fetch_entries(f, id), "~") ? "listed" : "not listed");
      ScanRun r;
      s_rm(f, sid, r, "/*", true, true);
      CHECK(r.st.ok() && !srv.tree.Has("/keep") && srv.tree.Has(dir ? "/~/inner" : "/~"));
      CHECK(!srv.Saw("DELETE / ") && !srv.Saw("DELETE /~ ") && !srv.Saw("DELETE /~/"));
      close_session(f, sid);
   }
}

// A PROPFIND reply names the directory that was asked for too: it is not one of its entries,
// at the root and for "/~name" either, so a pattern there can remove everything.
static void test_http_propfind_no_self_entry()
{
   static const char *const dirs[] = { "/", "/~bob", "/~bob/", "/pub" };
   assert(ResMgr::Set("http:use-propfind", 0, "yes") == 0);
   for(size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
      MockHttpServer srv;
      srv.EnablePropfind();
      const bool root = !strcmp(dirs[i], "/");
      const char *base = root ? "" : i == 3 ? "/pub" : "/~bob";
      xstring f1, sub, pattern;
      f1.setf("%s/f", base);
      sub.setf("%s/sub/g", base);
      pattern.setf("%s/*", base);
      srv.tree.AddFile(f1, "f");
      srv.tree.AddFile(sub, "g");
      srv.tree.AddFile("/zz/keep", "keep");
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid, id;
      http_url(srv, "", "/zz/", url);
      open_session(f, url, sid);
      const ApiFsOperation listed = run_list(f, sid, list_params(dirs[i], false, true), id);
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      (void)fprintf(stderr, "^propfind %s: state %d, %d entries, %d failed\n", dirs[i], static_cast<int>(listed.state),
                    list.count(), static_cast<int>(listed.items_failed));
      CHECK(listed.state == LFTP_API_FS_DONE && listed.items_failed == 0 && list.count() == (root ? 3 : 2));
      CHECK(find_entry(list, "f") && find_entry(list, "sub"));
      if(!root) {
         ScanRun r;
         s_rm(f, sid, r, pattern, true, true);
         CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_DONE && r.op.items_failed == 0);
         CHECK(!srv.tree.Has(f1) && !srv.tree.Has(sub) && srv.tree.IsDir(base) && srv.tree.Has("/zz/keep"));
      }
      close_session(f, sid);
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// A rename target that mmv composes: the "~" of a directory, moved into the root.
static void test_http_tilde_root_mmv_target()
{
   assert(ResMgr::Set("http:use-propfind", 0, "yes") == 0);   // it lists the "~"
   MockHttpServer srv;
   srv.EnablePropfind();
   srv.tree.AddFile("/pub/x", "x");
   srv.tree.AddFile("/pub/~", "below pub");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", "/pub/", url);
   open_session(f, url, sid);
   ScanRun r;
   s_mmv(f, sid, r, "/pub/*", "/");
   CHECK_RUN(r, run_failed(r, LFTP_API_ERR_INVALID_ARGUMENT, 1, 1));
   CHECK(srv.tree.Has("/x") && srv.tree.Has("/pub/~") && !srv.tree.Has("/~") && !srv.Saw("MOVE /pub/~ "));
   close_session(f, sid);
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// A session opened without the final "/" has a "file" as its directory: a relative
// operand is read next to it, so "./~" from "/pub" is the root's "~".
static void test_http_tilde_root_file_cwd()
{
   static const char *const operands[] = { "./~", "~/~", 0 };
   static const tilde_op_t ops[] = { T_RM, T_RM_R, T_MRM_R, T_MV_FROM, T_MKDIR, T_CAT };
   tilde_root_refused("/pub", operands, ops, static_cast<int>(sizeof(ops) / sizeof(ops[0])));
}

// "/~/" in the URL of a session is the directory "~", not the home: a relative operand
// passes through it.
static void test_http_tilde_root_url_cwd()
{
   static const char *const operands[] = { "inner", "./pub/x", 0 };
   static const tilde_op_t ops[] = { T_RM, T_RM_R, T_MRM_R, T_MV_FROM, T_MKDIR, T_CAT, T_LIST };
   tilde_root_refused("/~/", operands, ops, static_cast<int>(sizeof(ops) / sizeof(ops[0])));
}

// What keeps working: the home (the root), "~bob" at the root and "~" below a directory.
static void test_http_tilde_allowed()
{
   static const char *const cwds[] = { "/", "/pub/", "" };
   for(int c = 0; c < 3; c++) {
      MockHttpServer srv;
      tilde_root_tree(srv, true);
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid, id, message;
      http_url(srv, "", cwds[c], url);
      open_session(f, url, sid);
      // the session's own directory, and the home as a start of a listing
      static const char *const starts[] = { 0, ".", "~", "~/pub", "/~bob", "/pub" };
      for(int i = 0; i < 6; i++) {
         const ApiFsOperation done = run_list(f, sid, list_params(starts[i], false, true), id);
         if(done.state != LFTP_API_FS_DONE)
            (void)fprintf(stderr, "cwd \"%s\", list %s: %d \"%s\"\n", cwds[c], starts[i] ? starts[i] : "(none)",
                          static_cast<int>(done.error_code), S(done.error_message));
         CHECK(done.state == LFTP_API_FS_DONE);
      }
      const ApiFsOperation found = run_find(f, sid, "~/pub", id);
      CHECK(found.state == LFTP_API_FS_DONE && found.items_failed == 0);
      xstring bytes;
      lftp_api_fs_cat_params_t cp;
      memset(&cp, 0, sizeof(cp));
      static const char *const files[] = { "~/keep", "/~bob/f", "/pub/~", "~/pub/~" };
      static const char *const content[] = { "keep", "bob", "below pub", "below pub" };
      for(int i = 0; i < 4; i++) {
         cp.path = files[i];
         bytes.set(content[i]);
         check_cat(f, sid, cp, bytes);
      }
      // rm and mrm take "~/x"; mkdir, mv and mmv refuse every "~" operand by their own rule
      MutCall m = m_rm(f, sid, "~/keep");
      CHECK_CALL("rm ~/keep", m, m.done());
      ScanRun r;
      s_rm(f, sid, r, "~/~bob/f*", true, false);
      CHECK_RUN(r, run_done(r, 1));
      CHECK(!srv.tree.Has("/keep") && !srv.tree.Has("/~bob/f"));
      srv.tree.AddFile("/~bob/f", "bob");
      m = m_mkdir(f, sid, "/~bob/made/deep", true);
      CHECK_CALL("mkdir -p below ~bob", m, m.done());
      m = m_mkdir(f, sid, "/pub/sub/~", true);
      CHECK_CALL("mkdir -p ~ below a directory", m, m.done());
      CHECK(srv.tree.IsDir("/pub/sub/~"));
      m = m_mv(f, sid, "/pub/~", "/pub/moved");
      CHECK_CALL("mv /pub/~", m, m.done());
      m = m_mv(f, sid, "/pub/moved", "/pub/~");
      CHECK_CALL("mv onto /pub/~", m, m.done());
      m = m_rm(f, sid, "/~bob/f");
      CHECK_CALL("rm /~bob/f", m, m.done());
      m = m_rm(f, sid, "/pub/~");
      CHECK_CALL("rm /pub/~", m, m.done());
      CHECK(srv.tree.Has("/~/inner") && !srv.tree.Has("/pub/~") && !srv.tree.Has("/~bob/f"));
      close_session(f, sid);
   }
}

// FTP through an HTTP proxy: the home is "~", the proxy's login directory.
static void test_hftp_tilde_root()
{
   assert(ResMgr::Set("hftp:use-type", 0, "no") == 0);
   static const char *const root[] = { "/~", "~/~", "./~", "/~/inner", "pub/../~", 0 };
   static const tilde_op_t ops[] = { T_RM, T_RM_R, T_MRM_R, T_MV_FROM, T_MV_TO, T_MKDIR, T_LIST, T_CAT, T_FIND };
   for(int dir = 0; dir < 3; dir++) {   // 2: the allowed calls
      for(int o = 0; root[o]; o++) {
         for(int i = 0; i < static_cast<int>(sizeof(ops) / sizeof(ops[0])); i++) {
            if(dir == 2 && (o || i))
               continue;
            MockHttpServer srv;
            tilde_root_tree(srv, dir == 1);
            RemoteFixture f;
            f.servers.http = &srv;
            xstring proxy, sid, id, message;
            http_url(srv, "", "", proxy);
            assert(ResMgr::Set("hftp:proxy", 0, proxy) == 0);
            open_session(f, "hftp://127.0.0.1", sid);
            if(dir == 2) {
               ApiFsOperation done = run_list(f, sid, list_params(0, false, true), id);
               CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 2);   // the proxy parser leaves out "~bob" and "~"
               CHECK(find_entry(fetch_entries(f, id), "keep") && find_entry(fetch_entries(f, id), "pub"));
               done = run_list(f, sid, list_params("~/pub", false, true), id);
               CHECK(done.state == LFTP_API_FS_DONE && find_entry(fetch_entries(f, id), "x"));
               CHECK(srv.Saw("GET ftp://127.0.0.1/pub/ "));
               MutCall m = m_mkdir(f, sid, "pub/~");
               CHECK_CALL("hftp mkdir over the file", m, m.failed_with(LFTP_API_ERR_CONFLICT));
               // rm does not take "~/x" here (where "~" is, is not known): reading does
               lftp_api_fs_cat_params_t cp;
               memset(&cp, 0, sizeof(cp));
               xstring bytes;
               cp.path = "~/~bob/f";
               bytes.set("bob");
               check_cat(f, sid, cp, bytes);
               cp.path = "pub/~";
               bytes.set("below pub");
               check_cat(f, sid, cp, bytes);
               m = m_rm(f, sid, "pub/~");
               CHECK_CALL("hftp rm pub/~", m, m.done());
               CHECK(!srv.tree.Has("/pub/~") && srv.tree.Has("/~"));
            } else {
               const lftp_api_err_t code = tilde_call(f, sid, ops[i], root[o], message);
               const bool ok = code == LFTP_API_ERR_INVALID_ARGUMENT && !http_changed(srv)
                               && tilde_root_intact(srv, dir != 0);
               if(!ok)
                  (void)fprintf(stderr, "hftp, \"~\" %s, %s %s: code %d \"%s\"\n", dir ? "directory" : "file",
                                tilde_op_names[ops[i]], root[o], static_cast<int>(code), message.get());
               CHECK(ok);
            }
            close_session(f, sid);
         }
      }
   }
   assert(ResMgr::Set("hftp:proxy", 0, "") == 0);
   assert(ResMgr::Set("hftp:use-type", 0, "yes") == 0);
}

// ---------------------------------------------------------------------------
// HTTP: the path of a rename target that is checked is the path that is sent
// ---------------------------------------------------------------------------

// A decoded path of a request, without "/." components and a trailing slash.
static void http_plain_path(const char *text, size_t len, xstring &out)
{
   xstring raw;
   raw.nset(text, static_cast<int>(len));
   raw.set(xstring(url::decode(raw).get()));
   out.set("");
   for(const char *p = raw.get(); *p; ) {
      const size_t n = strcspn(p, "/");
      if(n > 0 && !(n == 1 && p[0] == '.')) {
         out.append('/');
         out.append(p, n);
      }
      p += n;
      if(*p)
         p++;
   }
   if(out.length() == 0)
      out.set("/");
}

// The last path with the name `leaf` that was asked about before the (one) MOVE, or
// before the end of the log without one, and the path of the Destination header.
static void http_move_paths(const MockHttpServer &srv, const char *leaf, xstring &checked, xstring &source,
                            xstring &destination)
{
   checked.set("");
   source.set("");
   destination.set("");
   xstring log(srv.log.get());
   for(char *line = strtok(log.get_non_const(), "\r\n"); line; line = strtok(0, "\r\n")) {
      if(!strncmp(line, "Destination: ", 13)) {
         const char *host = strstr(line, "://");
         assert(host != 0);
         const char *path = strchr(host + 3, '/');
         http_plain_path(path ? path : "/", strlen(path ? path : "/"), destination);
         return;
      }
      const char *sp = line[0] == 'c' ? strchr(line, ' ') : 0;
      const char *slash = sp ? strchr(sp + 1, ' ') : 0;
      if(!slash || slash[1] != '/')
         continue;
      const size_t len = strcspn(slash + 1, " ");
      xstring path;
      http_plain_path(slash + 1, len, path);
      if(!strncmp(sp + 1, "MOVE ", 5))
         source.set(path);
      else if(!strcmp(basename_ptr(path), leaf))
         checked.set(path);
   }
}

// A session's directory, and the one that its relative operands are read from: next to
// a path without the final "/".
struct HttpCwd {
   const char *cwd, *base;
   bool login;      // LoginSession() after the open: the directory is the home
};
static const HttpCwd http_cwds[] = {
   { "", "", false }, { "/", "", false }, { "/pub", "", false }, { "/pub/", "/pub", false },
   { "/pub/sub", "/pub", false }, { "/pub/sub/", "/pub/sub", false }
};

enum { TARGET_ABSENT, TARGET_COLLECTION, TARGET_FILE, TARGET_STATES };

static void http_rename_target(const HttpCwd &where, const char *target, bool pattern, int there, bool propfind)
{
   static const char *const dirs[] = { "", "/pub", "/sub", "/pub/sub", "/sub/sub", "/pub/sub/sub" };
   const int dir_count = static_cast<int>(sizeof(dirs) / sizeof(dirs[0]));
   MockHttpServer srv;
   if(propfind)
      srv.EnablePropfind();
   xstring want, from, joined;
   joined.setf("%s/%s", target[0] == '/' ? "" : where.base, target);
   http_plain_path(joined, joined.length(), want);
   const char *leaf = basename_ptr(target);
   for(int i = 0; i < dir_count; i++) {
      srv.tree.AddDir(dirs[i][0] ? dirs[i] : "/keepdir");
      xstring path;
      path.setf("%s/afile", dirs[i]);
      srv.tree.AddFile(path, dirs[i][0] ? dirs[i] : "root");
   }
   from.setf("%s/afile", where.base);
   if(!srv.tree.Has(from))
      srv.tree.AddFile(from, where.base);
   xstring sub;
   sub.setf("%s/sub", where.base);
   if(!srv.tree.Has(sub))
      srv.tree.AddDir(sub);
   if(pattern)
      srv.tree.AddDir(want);   // the destination of mmv, which must exist
   // a collection of the same name in every other directory
   for(int i = 0; i < dir_count; i++) {
      xstring path;
      path.setf("%s/%s", dirs[i], leaf);
      if(!strcmp(path, want))
         continue;
      path.append(pattern ? "/afile/precious" : "/precious");
      srv.tree.AddFile(path, "precious");
   }
   if(pattern)
      want.append("/afile");
   if(there == TARGET_COLLECTION) {
      xstring path;
      path.setf("%s/precious", want.get());
      srv.tree.AddFile(path, "precious");
   } else if(there == TARGET_FILE) {
      srv.tree.AddFile(want, "old");
   }
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   http_url(srv, "", where.cwd, url);
   open_session(f, url, sid);
   if(where.login)
      assert(f.sessions.LoginSession(sid, "joe", "pw", false, 0).ok());
   bool done, conflict;
   if(pattern) {
      ScanRun r;
      s_mmv(f, sid, r, "a*e", target, there == TARGET_FILE);
      done = run_done(r, 1);
      conflict = run_failed(r, LFTP_API_ERR_CONFLICT, 0, 1);
      show_run(r);
   } else {
      const MutCall c = m_mv(f, sid, "afile", target, there == TARGET_FILE);
      done = c.done();
      conflict = c.failed_with(LFTP_API_ERR_CONFLICT);
      show_call("mv", c);
   }
   xstring checked, source, destination;
   http_move_paths(srv, pattern ? "afile" : leaf, checked, source, destination);
   (void)fprintf(stderr, "cwd \"%s\"%s, %s to %s, target state %d, propfind %d: checked %s, MOVE %s, Destination %s, want %s\n",
                 where.cwd, where.login ? " after a login" : "", pattern ? "mmv" : "mv", target, there,
                 propfind ? 1 : 0, checked.get(), source.get(), destination.get(), want.get());
   int kept = 0;
   for(int i = 0; i < dir_count; i++) {
      xstring path;
      path.setf("%s/%s%s", dirs[i], leaf, pattern ? "/afile" : "");
      if(!strcmp(path, want))
         continue;
      path.append("/precious");
      CHECK(srv.tree.Has(path));   // what was there under another path stays
      kept++;
   }
   CHECK(kept >= dir_count - 1);
   if(there == TARGET_COLLECTION) {
      xstring path;
      path.setf("%s/precious", want.get());
      CHECK(conflict && !srv.Saw(" MOVE ") && srv.tree.Has(path) && srv.tree.Has(from));
   } else {
      CHECK_EQ(checked, want);
      CHECK_EQ(destination, checked);
      CHECK_EQ(source, from);
      CHECK(done);
      const MockNode *n = srv.tree.Find(want);
      CHECK(n && !n->IsDir() && !strcmp(n->content.get(), where.base[0] ? where.base : "root") && !srv.tree.Has(from));
   }
   close_session(f, sid);
}

static void http_rename_targets(const HttpCwd &where, bool pattern)
{
   static const char *const targets[] = { "x", "./x", "./~bak", "sub/~bak", "/pub/~bak" };
   for(int propfind = 0; propfind < 2; propfind++) {
      assert(ResMgr::Set("http:use-propfind", 0, propfind ? "yes" : "no") == 0);
      for(int t = 0; t < 5; t++) {
         for(int there = 0; there < TARGET_STATES; there++)
            http_rename_target(where, targets[t], pattern, there, propfind != 0);
      }
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

static void test_http_rename_target_mv()
{
   for(size_t c = 0; c < sizeof(http_cwds) / sizeof(http_cwds[0]); c++)
      http_rename_targets(http_cwds[c], false);
}

static void test_http_rename_target_mmv()
{
   for(size_t c = 0; c < sizeof(http_cwds) / sizeof(http_cwds[0]); c++)
      http_rename_targets(http_cwds[c], true);
}

static void test_http_rename_target_tilde_cwd()
{
   static const HttpCwd where[] = { { "/~bob", "", false }, { "/~bob/", "/~bob", false }, { "/pub/~bob", "/pub", false } };
   for(size_t c = 0; c < sizeof(where) / sizeof(where[0]); c++) {
      http_rename_targets(where[c], false);
      http_rename_targets(where[c], true);
   }
}

static void test_http_rename_target_login()
{
   static const HttpCwd where = { "/pub/", "", true };
   http_rename_targets(where, false);
   http_rename_targets(where, true);
}

// What a session opened without the final "/" reads: a relative operand is next to the
// path, "" and "." are the directory that holds it, and the path itself can be listed.
static void test_http_file_cwd_meaning()
{
   for(int propfind = 0; propfind < 2; propfind++) {
      assert(ResMgr::Set("http:use-propfind", 0, propfind ? "yes" : "no") == 0);
      for(int is_dir = 0; is_dir < 2; is_dir++) {
         MockHttpServer srv;
         if(propfind)
            srv.EnablePropfind();
         srv.tree.AddFile("/area/f", "outer");
         srv.tree.AddFile("/area/d/deep", "deep");
         if(is_dir) {
            srv.tree.AddFile("/area/pub/f", "inner");
            srv.tree.AddFile("/area/pub/d/wrong", "wrong");
         } else {
            srv.tree.AddFile("/area/pub", "a file");
         }
         RemoteFixture f;
         f.servers.http = &srv;
         xstring url, sid, id, bytes;
         http_url(srv, "", "/area/pub", url);
         open_session(f, url, sid);
         static const char *const same[] = { 0, "", "." };
         for(int i = 0; i < 3; i++) {
            const ApiFsOperation done = run_list(f, sid, list_params(same[i], false, true), id);
            CHECK(done.state == LFTP_API_FS_DONE);
            CHECK(find_entry(fetch_entries(f, id), "f") && find_entry(fetch_entries(f, id), "d")
                  && find_entry(fetch_entries(f, id), "pub"));
         }
         ApiFsOperation done = run_list(f, sid, list_params("d", false, true), id);
         CHECK(done.state == LFTP_API_FS_DONE && find_entry(fetch_entries(f, id), "deep"));
         done = run_list(f, sid, list_params("pub", true, true), id);
         CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
         CHECK(find_entry(fetch_entries(f, id), "pub") != 0);
         done = run_list(f, sid, list_params("/area/pub", false, true), id);
         CHECK(done.state == LFTP_API_FS_DONE && find_entry(fetch_entries(f, id), is_dir ? "f" : "pub"));
         done = run_find(f, sid, ".", id);
         CHECK(done.state == LFTP_API_FS_DONE && find_entry(fetch_entries(f, id), "deep"));
         done = run_find(f, sid, "d", id);
         CHECK(done.state == LFTP_API_FS_DONE && find_entry(fetch_entries(f, id), "deep"));
         lftp_api_fs_cat_params_t cp;
         memset(&cp, 0, sizeof(cp));
         cp.path = "f";
         bytes.set("outer");
         check_cat(f, sid, cp, bytes);
         cp.path = "d/deep";
         bytes.set("deep");
         check_cat(f, sid, cp, bytes);
         if(!is_dir) {
            cp.path = "pub";
            bytes.set("a file");
            check_cat(f, sid, cp, bytes);
         }
         CHECK(f.fs.IdleWorkerCount() == 1);   // the connection was handed back each time
         // the session itself still has the path it was opened with
         ApiSessionInfo info;
         assert(f.sessions.GetSession(sid, &info).ok());
         (void)fprintf(stderr, "session cwd %s\n", S(info.remote_cwd));
         CHECK_EQ(S(info.remote_cwd), "/area/pub");
         MutCall m = m_mkdir(f, sid, "made");
         CHECK_CALL("mkdir", m, m.done() && srv.tree.IsDir("/area/made"));
         m = m_rm(f, sid, "f");
         CHECK_CALL("rm", m, m.done() && !srv.tree.Has("/area/f"));
         CHECK(!is_dir || srv.tree.Has("/area/pub/f"));
         // guarded are the directory the operands are read from and the session's own
         ScanRun g;
         s_rm(f, sid, g, "/area", false, true);
         CHECK_RUN(g, g.code() == LFTP_API_ERR_INVALID_ARGUMENT && srv.tree.Has("/area/d/deep"));
         if(is_dir && !propfind) {
            s_rm(f, sid, g, "/area/pub", false, true);
            CHECK_RUN(g, g.code() == LFTP_API_ERR_INVALID_ARGUMENT && srv.tree.Has("/area/pub/f"));
         }
         close_session(f, sid);
      }
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// What api.h says of a session opened as "http://host/dir": a verified open that finds
// "dir" to be a directory (a PROPFIND answer), or a cd, makes relative operands be read
// inside it.
static void test_http_file_cwd_becomes_dir()
{
   assert(ResMgr::Set("http:use-propfind", 0, "yes") == 0);
   MockHttpServer srv;
   srv.EnablePropfind();
   srv.tree.AddFile("/area/g", "outer");
   srv.tree.AddFile("/area/pub/g", "inner");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid, bytes;
   http_url(srv, "", "/area/pub", url);
   lftp_api_fs_cat_params_t cp;
   memset(&cp, 0, sizeof(cp));
   cp.path = "g";

   open_session(f, url, sid);   // not verified: next to "pub"
   bytes.set("outer");
   check_cat(f, sid, cp, bytes);
   ApiSessionInfo info;
   assert(f.sessions.ChangeRemoteDir(sid, "/area/pub", false, &info).ok());
   bytes.set("inner");
   check_cat(f, sid, cp, bytes);
   close_session(f, sid);

   open_verified(f, url, sid);
   check_cat(f, sid, cp, bytes);
   close_session(f, sid);
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// The session's own directory (Ruling 49): "http://host/area/pub" reads relative operands
// in "/area", and neither "/area" nor "/area/pub" may be removed or moved.
struct HttpOwnDir {
   const char *open;      // the path of the session's URL
   char op;               // 'r' rm, 'R' rm -r, 'M' mrm -r, 'm' mrm, 'v' mv, 'V' mmv
   const char *what;
};

static const char *const own_dir_files[] = {
   "/area/pub/f", "/area/pub/d/deep", "/area/other/h", "/area/d/x", "/area/d/y", "/area/doc.txt", "/area/a b%41/f",
   "/pub/f", "/pub/z", "/~bob/f", "/~bob/sub/f", "/~bob/sub2/f", "/afile"
};
static const int own_dir_file_count = static_cast<int>(sizeof(own_dir_files) / sizeof(own_dir_files[0]));

static void own_dir_tree(MockHttpServer &srv, bool propfind)
{
   if(propfind)
      srv.EnablePropfind();
   for(int i = 0; i < own_dir_file_count; i++)
      srv.tree.AddFile(own_dir_files[i], own_dir_files[i]);
   srv.tree.AddDir("/dst");
}

static int own_dir_files_left(const MockHttpServer &srv)
{
   int left = 0;
   for(int i = 0; i < own_dir_file_count; i++)
      left += srv.tree.Has(own_dir_files[i]) ? 1 : 0;
   return left;
}

static void own_dir_call(RemoteFixture &f, const char *sid, const HttpOwnDir &t, ScanRun &r)
{
   MutCall c;
   switch(t.op) {
   case 'r': s_rm(f, sid, r, t.what, false, false); return;
   case 'R': s_rm(f, sid, r, t.what, false, true); return;
   case 'm': s_rm(f, sid, r, t.what, true, false); return;
   case 'M': s_rm(f, sid, r, t.what, true, true); return;
   case 'V': s_mmv(f, sid, r, t.what, "/dst"); return;
   case 'v': c = m_mv(f, sid, t.what, "/dst/z"); break;
   default: abort();
   }
   r.st = c.st;
   r.op = c.op;
   r.errors.set("\n");
}

static void test_http_own_dir_refused()
{
   static const HttpOwnDir calls[] = {
      { "/area/pub", 'R', "/area/pub" }, { "/area/pub", 'R', "/area/pub/" }, { "/area/pub", 'R', "//area/./pub" },
      { "/area/pub", 'R', "pub" }, { "/area/pub", 'R', "./pub" }, { "/area/pub", 'R', "pub/" },
      { "/area/pub", 'r', "pub" },
      { "/area/pub", 'v', "/area/pub" }, { "/area/pub", 'v', "pub" }, { "/area/pub", 'v', "./pub" },
      { "/area/pub", 'M', "/area/*" }, { "/area/pub", 'M', "*" }, { "/area/pub", 'M', "./p*" }, { "/area/pub", 'M', "/ar*/pub" },
      { "/area/pub", 'V', "/area/*" }, { "/area/pub", 'V', "*" }, { "/area/pub", 'R', "/area" },
      { "/pub", 'M', "/*" }, { "/pub", 'M', "*" }, { "/pub", 'R', "/pub" }, { "/pub", 'R', "pub" }, { "/pub", 'v', "/pub" },
      { "/pub", 'V', "/p*" },
      { "/~bob", 'R', "/~bob" }, { "/~bob", 'v', "/~bob" }, { "/~bob", 'R', "./~bob" },
      { "/~bob/sub", 'R', "sub" }, { "/~bob/sub", 'v', "./sub" }, { "/~bob/sub", 'M', "s*" }, { "/~bob/sub", 'V', "s*" },
      { "/~/pub", 'R', "pub" }, { "/~/pub", 'r', "afile" }, { "/~/pub", 'M', "p*" },
      { "/area/doc.txt", 'r', "doc.txt" }, { "/area/doc.txt", 'r', "/area/doc.txt" }, { "/area/doc.txt", 'm', "*.txt" },
      { "/area/doc.txt", 'v', "doc.txt" },
      { "/area/a%20b%2541", 'R', "/area/a b%41" }, { "/area/a%20b%2541", 'R', "a b%41" }, { "/area/a%20b%2541", 'M', "a*" }
   };
   for(int propfind = 0; propfind < 2; propfind++) {
      assert(ResMgr::Set("http:use-propfind", 0, propfind ? "yes" : "no") == 0);
      for(size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
         const HttpOwnDir &t = calls[i];
         MockHttpServer srv;
         own_dir_tree(srv, propfind != 0);
         RemoteFixture f;
         f.servers.http = &srv;
         xstring url, sid;
         http_url(srv, "", t.open, url);
         open_session(f, url, sid);
         ScanRun r;
         own_dir_call(f, sid, t, r);
         (void)fprintf(stderr, "open %s, %c %s, propfind %d: start %d, state %d, code %d \"%s%s\"\n", t.open, t.op, t.what,
                       propfind, static_cast<int>(r.st.code), static_cast<int>(r.op.state),
                       static_cast<int>(r.op.error_code), S(r.st.message), S(r.op.error_message));
         CHECK_RUN(r, r.code() == LFTP_API_ERR_INVALID_ARGUMENT);
         CHECK(!srv.Saw(" DELETE ") && !srv.Saw(" MOVE "));
         CHECK(own_dir_files_left(srv) == own_dir_file_count && srv.tree.IsDir("/dst"));
         // The answer is known without a listing, unless a pattern has to be expanded or the
         // cwd begins with "~" ("/~name"), which is only placed once connected.
         if(t.op != 'M' && t.op != 'm' && t.op != 'V' && strncmp(t.open, "/~", 2) != 0)
            CHECK_RUN(r, !r.st.ok() && srv.log.length() == 0);
         close_session(f, sid);
      }
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// The HTML index of the root does not show "/~bob" (a pattern has no match there); a PROPFIND
// listing does, and then the match is refused.
static void test_http_own_dir_tilde_patterns()
{
   static const HttpOwnDir calls[] = {
      { "/~bob", 'M', "/*bob" }, { "/~bob", 'M', "*bob" }, { "/~bob", 'M', "/~b*" }, { "/~bob", 'M', "./~b*" },
      { "/~bob", 'V', "/*bob" }, { "/~bob", 'V', "/~b*" }
   };
   for(int propfind = 0; propfind < 2; propfind++) {
      assert(ResMgr::Set("http:use-propfind", 0, propfind ? "yes" : "no") == 0);
      for(size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
         MockHttpServer srv;
         own_dir_tree(srv, propfind != 0);
         RemoteFixture f;
         f.servers.http = &srv;
         xstring url, sid;
         http_url(srv, "", calls[i].open, url);
         open_session(f, url, sid);
         ScanRun r;
         own_dir_call(f, sid, calls[i], r);
         (void)fprintf(stderr, "open %s, %c %s, propfind %d\n", calls[i].open, calls[i].op, calls[i].what, propfind);
         show_run(r);
         CHECK_RUN(r, r.code() == (propfind ? LFTP_API_ERR_INVALID_ARGUMENT : LFTP_API_ERR_NOT_FOUND));
         CHECK(!srv.Saw(" DELETE ") && !srv.Saw(" MOVE ") && own_dir_files_left(srv) == own_dir_file_count);
         close_session(f, sid);
      }
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// What stays possible: everything beside the own directory and inside it.
static void test_http_own_dir_controls()
{
   static const struct { HttpOwnDir call; const char *cd; const char *gone; int left; } calls[] = {
      { { "/area/pub", 'r', "d/x" }, 0, "/area/d/x", own_dir_file_count - 1 },
      { { "/area/pub", 'R', "/area/other" }, 0, "/area/other", own_dir_file_count - 1 },
      { { "/area/pub", 'M', "o*" }, 0, "/area/other", own_dir_file_count - 1 },
      { { "/area/pub", 'v', "other" }, 0, "/area/other", own_dir_file_count - 1 },
      { { "/area/pub", 'V', "d*" }, 0, "/area/d", own_dir_file_count - 3 },
      { { "/area/pub", 'M', "pub/d*" }, 0, "/area/pub/d", own_dir_file_count - 1 },
      { { "/area/pub", 'R', "/pub" }, 0, "/pub", own_dir_file_count - 2 },
      { { "/pub", 'r', "afile" }, 0, "/afile", own_dir_file_count - 1 },
      { { "/pub", 'R', "/area/pub" }, 0, "/area/pub", own_dir_file_count - 2 },
      { { "/~bob", 'r', "afile" }, 0, "/afile", own_dir_file_count - 1 },
      { { "/~bob", 'M', "/~bob/s*" }, 0, "/~bob/sub", own_dir_file_count - 2 },
      { { "/~bob", 'V', "a*e" }, 0, "/afile", own_dir_file_count - 1 },
      { { "/~bob", 'v', "/pub" }, 0, "/pub", own_dir_file_count - 2 },
      { { "/~bob/sub", 'r', "f" }, 0, "/~bob/f", own_dir_file_count - 1 },
      { { "/~bob/sub", 'R', "sub2" }, 0, "/~bob/sub2", own_dir_file_count - 1 },
      { { "/~/pub", 'R', "~/pub" }, 0, "/pub", own_dir_file_count - 2 },   // "/~" of a URL is no home
      { { "/area/", 'R', "pub" }, 0, "/area/pub", own_dir_file_count - 2 },
      { { "/area/pub/", 'r', "f" }, 0, "/area/pub/f", own_dir_file_count - 1 },
      { { "/area/pub", 'R', "pub" }, "/area/", "/area/pub", own_dir_file_count - 2 },
      { { "/area/pub", 'R', "/area/pub" }, "/area", "/area/pub", own_dir_file_count - 2 }
   };
   for(size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
      const HttpOwnDir &t = calls[i].call;
      MockHttpServer srv;
      own_dir_tree(srv, false);
      srv.EnablePropfind();   // a directory is removed only if the server says that it is empty
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid;
      http_url(srv, "", t.open, url);
      open_session(f, url, sid);
      ApiSessionInfo info;
      if(calls[i].cd)
         assert(f.sessions.ChangeRemoteDir(sid, calls[i].cd, false, &info).ok());
      ScanRun r;
      own_dir_call(f, sid, t, r);
      (void)fprintf(stderr, "open %s, cd %s, %c %s: start %d, state %d, code %d \"%s%s\"\n", t.open,
                    calls[i].cd ? calls[i].cd : "-", t.op, t.what, static_cast<int>(r.st.code),
                    static_cast<int>(r.op.state), static_cast<int>(r.op.error_code), S(r.st.message), S(r.op.error_message));
      CHECK_RUN(r, r.st.ok() && r.op.state == LFTP_API_FS_DONE && r.op.items_failed == 0);
      CHECK(!srv.tree.Has(calls[i].gone) && own_dir_files_left(srv) == calls[i].left);
      close_session(f, sid);
   }
   // opened with the final "/": the directory itself stays guarded, as before
   static const HttpOwnDir refused[] = { { "/area/pub/", 'R', "/area/pub" }, { "/area/pub/", 'M', "/area/*" }, { "/area/pub/", 'v', "/area/pub" } };
   for(size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
      MockHttpServer srv;
      own_dir_tree(srv, false);
      RemoteFixture f;
      f.servers.http = &srv;
      xstring url, sid;
      http_url(srv, "", refused[i].open, url);
      open_session(f, url, sid);
      ScanRun r;
      own_dir_call(f, sid, refused[i], r);
      CHECK_RUN(r, r.code() == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(!srv.Saw(" DELETE ") && !srv.Saw(" MOVE ") && own_dir_files_left(srv) == own_dir_file_count);
      close_session(f, sid);
   }
}

// ---------------------------------------------------------------------------
// HTTP with http:use-propfind on: a directory "/~name"
// ---------------------------------------------------------------------------

static void propfind_home_tree(MockHttpServer &srv)
{
   srv.EnablePropfind();
   srv.tree.AddFile("/f", "root");
   srv.tree.AddFile("/rootonly", "root");
   srv.tree.AddFile("/~bob/f", "bob");
   srv.tree.AddFile("/~bob/bobonly", "bob");
   srv.tree.AddFile("/~bob/d/deep", "bob");
   srv.tree.AddDir("/pub");
}

// True when nothing failed but the entry that core makes of the directory itself: a PROPFIND
// listing of "/~bob/" holds "~bob" (HttpDirXML.cc compares "~bob" with "/~bob"). It names
// nothing, so it can only be an item error.
static bool only_self_entries(const char *errors)
{
   xstring rest(errors);
   for(char *line = strtok(rest.get_non_const(), "\n"); line; line = strtok(0, "\n")) {
      // 5 (CONFLICT): a directory is left because an entry below it failed
      if(strncmp(line, "/~bob/~bob ", 11) != 0 && strncmp(line, "/~bob/d/d ", 10) != 0
         && strcmp(line, "/~bob 5") != 0 && strcmp(line, "/~bob/d 5") != 0) {
         (void)fprintf(stderr, "unexpected item error: %s\n", line);
         return false;
      }
   }
   return true;
}

static void test_http_propfind_home_dir()
{
   assert(ResMgr::Set("http:use-propfind", 0, "yes") == 0);
   static const char *const cwds[] = { "", "/pub/", "/~bob/", "/~bob" };
   for(int c = 0; c < 4; c++) {
      for(int op = 0; op < (c == 2 ? 2 : 5); op++) {   // "/~bob/" as the cwd: changes are refused, its place is not known
         MockHttpServer srv;
         propfind_home_tree(srv);
         RemoteFixture f;
         f.servers.http = &srv;
         xstring url, sid, id;
         http_url(srv, "", cwds[c], url);
         open_session(f, url, sid);
         ScanRun r;
         if(op == 0) {
            const ApiFsOperation done = run_list(f, sid, list_params("/~bob", false, true), id);
            xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
            CHECK(done.state == LFTP_API_FS_DONE && find_entry(list, "f") && find_entry(list, "bobonly"));
            CHECK(!find_entry(list, "rootonly") && !find_entry(list, "pub"));
         } else if(op == 1) {
            const ApiFsOperation done = run_find(f, sid, "/~bob", id);
            xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
            CHECK(done.state == LFTP_API_FS_DONE && done.items_failed <= 2);
            CHECK(find_entry(list, "bobonly") && find_entry(list, "deep") && !find_entry(list, "rootonly"));
         } else if(op == 2) {
            s_rm(f, sid, r, "/~bob/*o*", true, false);
            CHECK_RUN(r, r.st.ok() && r.op.items_ok == 1 && only_self_entries(r.errors));
            CHECK(!srv.tree.Has("/~bob/bobonly") && srv.tree.Has("/~bob/f") && srv.tree.Has("/~bob/d/deep"));
            // with -r the entry "/~bob/~bob" cannot be listed, which ends the operation: never DONE with matches left
            s_rm(f, sid, r, "/~bob/*", true, true);
            CHECK_RUN(r, r.st.ok() && (r.op.state == LFTP_API_FS_FAILED
                                       || (!srv.tree.Has("/~bob/f") && !srv.tree.Has("/~bob/d"))));
         } else if(op == 3) {
            s_mmv(f, sid, r, "/~bob/*", "/pub");
            CHECK_RUN(r, r.st.ok() && r.op.items_ok == 3 && only_self_entries(r.errors));
            CHECK(srv.tree.Has("/pub/f") && srv.tree.Has("/pub/bobonly") && srv.tree.Has("/pub/d/deep"));
         } else {
            s_rm(f, sid, r, "/~bob", false, true);
            if(c == 3) {   // the session's own directory
               CHECK_RUN(r, r.code() == LFTP_API_ERR_INVALID_ARGUMENT);
               CHECK(srv.tree.Has("/~bob/f") && srv.tree.Has("/~bob/bobonly") && srv.tree.Has("/~bob/d/deep"));
            } else {
               CHECK_RUN(r, r.st.ok() && only_self_entries(r.errors));
               CHECK(!srv.tree.Has("/~bob/f") && !srv.tree.Has("/~bob/bobonly") && !srv.tree.Has("/~bob/d/deep"));
            }
         }
         CHECK(srv.tree.Has("/f") && srv.tree.Has("/rootonly"));
         CHECK(!srv.Saw("DELETE /f ") && !srv.Saw("DELETE / ") && !srv.Saw("MOVE /f "));
         close_session(f, sid);
      }
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

static int run_access(MockHttpServer &srv, FileAccess *fa)
{
   int res = FileAccess::IN_PROGRESS;
   for(int k = 0; k < PUMP_LIMIT && res == FileAccess::IN_PROGRESS; k++) {
      srv.Step();
      SMTask::Schedule();
      res = fa->Done();
      usleep(300);
   }
   return res;
}

// What the "cd" and "rm" commands do (cmd_cd: Path::Change and PathVerify; and Chdir), on
// a session with a password: the file deleted is the one in the directory entered.
static void test_http_propfind_cd_home_rm()
{
   assert(ResMgr::Set("http:use-propfind", 0, "yes") == 0);
   static const char *const dirs[] = { "/~bob", "/~bob/", "/~bob/d", "/pub", "~" };
   static const char *const deleted[] = { "/~bob/f", "/~bob/f", "/~bob/d/f", "/pub/f", "/f" };
   for(int how = 0; how < 2; how++) {
      for(int i = 0; i < 5; i++) {
         MockHttpServer srv;
         propfind_home_tree(srv);
         srv.tree.AddFile("/pub/f", "pub");
         srv.tree.AddFile("/~bob/d/f", "bob");
         srv.RequireAuth("joe", "sEcret99");
         xstring port, url;
         port.setf("%d", srv.Port());
         SMTaskRef<FileAccess> fa(FileAccess::New("http", "127.0.0.1", port));
         assert(fa.get() != 0);
         fa->Login("joe", "sEcret99");
         url.setf("http://127.0.0.1:%s/pub/", port.get());
         fa->SetCwd(FileAccess::Path("/pub", false, url));
         if(how) {
            fa->Chdir(dirs[i], true);
         } else {
            FileAccess::Path to(fa->GetCwd());
            to.Change(dirs[i], false);
            fa->PathVerify(to);
         }
         CHECK(run_access(srv, fa.get_non_const()) == FileAccess::OK);
         fa->Close();
         const char *cwd_url = fa->GetCwd().url.get();
         (void)fprintf(stderr, "cd %s: path %s, url %s\n", dirs[i], fa->GetCwd().path.get(), cwd_url ? cwd_url : "-");
         CHECK(!cwd_url || (!strstr(cwd_url, "sEcret99") && !strstr(cwd_url, "joe")));
         CHECK(!strstr(fa->GetConnectURL().get(), "sEcret99"));
         fa->Remove("f");
         CHECK(run_access(srv, fa.get_non_const()) == FileAccess::OK);
         fa->Close();
         static const char *const all[] = { "/~bob/f", "/~bob/d/f", "/pub/f", "/f" };
         for(int k = 0; k < 4; k++)
            CHECK(srv.tree.Has(all[k]) == (strcmp(all[k], deleted[i]) != 0));
         CHECK(!srv.Saw("sEcret99"));   // only in the Authorization header, encoded
         fa->Disconnect();
      }
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// ---------------------------------------------------------------------------
// A given directory and validate-only
// ---------------------------------------------------------------------------

enum change_t { C_RM, C_RM_R, C_MRM, C_MRM_R, C_RMDIR, C_CHMOD, C_CHMOD_R, C_MV, C_MMV, C_LN, C_MKDIR, C_COUNT };

// `a`: the path or pattern (MV: from, LN: target); `b`: MV to, MMV dest_dir, LN link_path.
static ApiStatus start_change(FilesystemService &fs, const char *sid, change_t c, const char *a, const char *b,
                              const FsStartOptions *opt, ApiFsOperation *out)
{
   const char *paths[1] = { a };
   if(c == C_MKDIR)
      return fs.StartMkdir(sid, paths_params(paths, 1), out, opt);
   if(c == C_RMDIR)
      return fs.StartRmdir(sid, paths_params(paths, 1), out, opt);
   if(c == C_RM || c == C_RM_R || c == C_MRM || c == C_MRM_R) {
      lftp_api_fs_rm_params_t p;
      memset(&p, 0, sizeof(p));
      p.paths = paths;
      p.path_count = 1;
      p.recursive = c == C_RM_R || c == C_MRM_R;
      p.patterns = c == C_MRM || c == C_MRM_R;
      return fs.StartRm(sid, p, out, opt);
   }
   if(c == C_CHMOD || c == C_CHMOD_R) {
      lftp_api_fs_chmod_params_t p;
      memset(&p, 0, sizeof(p));
      p.paths = paths;
      p.path_count = 1;
      p.mode = b ? b : "700";
      p.recursive = c == C_CHMOD_R;
      return fs.StartChmod(sid, p, out, opt);
   }
   if(c == C_MV) {
      lftp_api_fs_mv_params_t p;
      memset(&p, 0, sizeof(p));
      p.from = a;
      p.to = b;
      return fs.StartMv(sid, p, out, opt);
   }
   if(c == C_MMV) {
      lftp_api_fs_mmv_params_t p;
      memset(&p, 0, sizeof(p));
      p.patterns = paths;
      p.pattern_count = 1;
      p.dest_dir = b;
      return fs.StartMmv(sid, p, out, opt);
   }
   lftp_api_fs_ln_params_t p;
   memset(&p, 0, sizeof(p));
   p.target = a;
   p.link_path = b;
   p.symbolic = 1;
   return fs.StartLn(sid, p, out, opt);
}

static MutCall change(RemoteFixture &f, const char *sid, change_t c, const char *a, const char *b,
                      const FsStartOptions *opt)
{
   MutCall m;
   ApiFsOperation started;
   m.st = start_change(f.fs, sid, c, a, b, opt, &started);
   m.ran = m.st.ok();
   if(m.ran) {
      xstring id(S(started.op_id));
      m.op = wait_op(f, id);
      assert(f.fs.ReleaseOperation(id).ok());
   }
   return m;
}

static void cd_to(RemoteFixture &f, const char *sid, const char *path)
{
   ApiSessionInfo info;
   ApiStatus st = f.sessions.ChangeRemoteDir(sid, path, false, &info);
   if(!st.ok())
      (void)fprintf(stderr, "cd %s: %d %s\n", path, static_cast<int>(st.code), S(st.message));
   CHECK(st.ok());
}

static void session_is_at(RemoteFixture &f, const char *sid, const char *dir)
{
   ApiSessionInfo info;
   assert(f.sessions.GetSession(sid, &info).ok());
   CHECK_EQ(S(info.remote_cwd), dir);
}

// The same entries below ROOT/a (the given directory) and ROOT/b (the session's).
static void twin_tree(MockTree &t, const char *root)
{
   static const char *const sides[] = { "a", "b" };
   for(int i = 0; i < 2; i++) {
      xstring p;
      p.setf("%s/%s/f1", root, sides[i]);
      t.AddFile(p, "1", 0644);
      p.setf("%s/%s/f2", root, sides[i]);
      t.AddFile(p, "2", 0644);
      p.setf("%s/%s/d/x", root, sides[i]);
      t.AddFile(p, "x", 0644);
      p.setf("%s/%s/e", root, sides[i]);
      t.AddDir(p);
      p.setf("%s/%s/dest", root, sides[i]);
      t.AddDir(p);
   }
   xstring p;
   p.setf("%s/b/only-b", root);
   t.AddFile(p, "b", 0644);
}

struct GivenCase {
   change_t c;
   int http;                  // HTTP has this change
   const char *a, *b;
   const char *gone, *made;   // below the directory the change acts in; 0: none
};

static const GivenCase given_cases[] = {
   { C_RM, 1, "f1", 0, "f1", 0 },
   { C_RM_R, 1, "d", 0, "d", 0 },
   { C_MRM, 1, "f*", 0, "f1", 0 },
   { C_MRM_R, 1, "d*", 0, "d", 0 },
   { C_RMDIR, 0, "e", 0, "e", 0 },
   { C_MV, 1, "f1", "moved", "f1", "moved" },
   { C_MMV, 1, "f*", "dest", "f1", "dest/f1" },
   { C_LN, 0, "f1", "lnk", 0, "lnk" },
   { C_MKDIR, 1, "new", 0, 0, "new" },
   { C_CHMOD, 0, "f1", "700", 0, 0 },
   { C_CHMOD_R, 0, "d", "700", 0, 0 },
};

static const char *at(const char *root, const char *side, const char *name)
{
   xstring &p = xstring::get_tmp(root);
   return p.append('/').append(side).append('/').append(name).get();
}

static void check_twin_result(const MockTree &t, const char *root, const GivenCase &g)
{
   if(g.gone) {
      CHECK(!t.Has(at(root, "a", g.gone)));
      CHECK(t.Has(at(root, "b", g.gone)));
   }
   if(g.made) {
      CHECK(t.Has(at(root, "a", g.made)));
      CHECK(!t.Has(at(root, "b", g.made)));
   }
   if(g.c == C_CHMOD || g.c == C_CHMOD_R) {
      CHECK(t.Find(at(root, "a", g.a))->mode == 0700);
      CHECK(t.Find(at(root, "b", g.a))->mode != 0700);
   }
}

// After the change the session is where it was, and reads show that directory.
static void check_session_untouched(RemoteFixture &f, const char *sid, const char *dir)
{
   session_is_at(f, sid, dir);
   xstring id;
   ApiFsOperation done = run_list(f, sid, list_params(0, false, true), id);
   CHECK(done.state == LFTP_API_FS_DONE);
   CHECK(find_entry(fetch_entries(f, id), "only-b") != 0);
}

static void test_given_cwd_ftp_and_http()
{
   for(int http = 0; http < 2; http++) {
      const char *root = http ? "/pub" : "/home/alice";
      for(size_t i = 0; i < sizeof(given_cases) / sizeof(given_cases[0]); i++) {
         const GivenCase &g = given_cases[i];
         if(http && !g.http)
            continue;
         MockFtpServer ftp;
         MockHttpServer web;
         RemoteFixture f;
         xstring url, sid, dir_a, dir_b;
         dir_a.setf("%s/a", root);
         dir_b.setf("%s/b", root);
         if(http) {
            twin_tree(web.tree, root);
            web.EnablePropfind();   // a directory is removed only if the server says that it is empty
            f.servers.http = &web;
            http_url(web, "", "/pub/a/", url);
         } else {
            twin_tree(ftp.tree, root);
            f.servers.ftp = &ftp;
            ftp_url(ftp, "alice", "goodpass", url);
         }
         open_session(f, url, sid);
         cd_to(f, sid, dir_a);
         FileAccess::Path captured;
         assert(f.sessions.GetRemoteCwdPath(sid, &captured).ok());
         cd_to(f, sid, dir_b);
         ApiSessionInfo before;
         assert(f.sessions.GetSession(sid, &before).ok());
         FsStartOptions opt;
         opt.cwd = &captured;
         MutCall c = change(f, sid, g.c, g.a, g.b, &opt);
         CHECK_CALL(g.a, c, c.done());
         check_twin_result(http ? web.tree : ftp.tree, root, g);
         check_session_untouched(f, sid, S(before.remote_cwd));
         close_session(f, sid);
      }
   }
}

static void test_given_cwd_fish()
{
   for(size_t i = 0; i < sizeof(given_cases) / sizeof(given_cases[0]); i++) {
      const GivenCase &g = given_cases[i];
      Dirs d;
      assert(mkdir(d.sub("fish-root"), 0700) == 0);
      static const char *const dirs[] = { "a", "a/d", "a/e", "a/dest", "b", "b/d", "b/e", "b/dest" };
      for(size_t k = 0; k < sizeof(dirs) / sizeof(dirs[0]); k++) {
         xstring rel;
         rel.setf("fish-root/%s", dirs[k]);
         assert(mkdir(d.sub(rel), 0700) == 0);
         assert(chmod(d.sub(rel), 0755) == 0);
      }
      static const char *const files[] = { "a/f1", "a/f2", "a/d/x", "b/f1", "b/f2", "b/d/x", "b/only-b" };
      for(size_t k = 0; k < sizeof(files) / sizeof(files[0]); k++) {
         xstring rel;
         rel.setf("fish-root/%s", files[k]);
         write_file(d.sub(rel), "x");
         assert(chmod(d.sub(rel), 0644) == 0);
      }
      xstring script, root;
      root.set(d.sub("fish-root"));
      make_fish_script(d, root, script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid, dir_a, dir_b;
      open_mock_verified(f, "fish", sid);
      dir_a.setf("%s/a", root.get());
      dir_b.setf("%s/b", root.get());
      cd_to(f, sid, dir_a);
      FileAccess::Path captured;
      assert(f.sessions.GetRemoteCwdPath(sid, &captured).ok());
      cd_to(f, sid, dir_b);
      FsStartOptions opt;
      opt.cwd = &captured;
      MutCall c = change(f, sid, g.c, g.a, g.b, &opt);
      CHECK_CALL(g.a, c, c.done());
      if(g.gone) {
         CHECK(!file_exists(at(root, "a", g.gone)));
         CHECK(file_exists(at(root, "b", g.gone)));
      }
      if(g.made) {
         CHECK(file_exists(at(root, "a", g.made)));
         CHECK(!file_exists(at(root, "b", g.made)));
      }
      if(g.c == C_CHMOD || g.c == C_CHMOD_R) {
         struct stat sb;
         CHECK(stat(at(root, "a", g.a), &sb) == 0 && (sb.st_mode & 0777) == 0700);
         CHECK(stat(at(root, "b", g.a), &sb) == 0 && (sb.st_mode & 0777) != 0700);
      }
      check_session_untouched(f, sid, dir_b);
      close_session(f, sid);
   }
}

// Every SFTP connection to the mock has a tree of its own: the request log tells.
static void test_given_cwd_sftp()
{
   static const struct {
      change_t c;
      const char *a, *b, *request;
   } cases[] = {
      { C_RM, "inner.txt", 0, "REMOVE /home/test/sub/inner.txt\n" },
      { C_RM_R, "inner.txt", 0, "REMOVE /home/test/sub/inner.txt\n" },
      { C_MRM, "inner*", 0, "REMOVE /home/test/sub/inner.txt\n" },
      { C_MV, "inner.txt", "moved", "/home/test/sub/moved" },
      { C_MMV, "inner*", "/home/test", "RENAME /home/test/sub/inner.txt" },
      { C_LN, "inner.txt", "lnk", "/home/test/sub/lnk" },
      { C_MKDIR, "new", 0, "MKDIR /home/test/sub/new\n" },
      { C_CHMOD, "inner.txt", "600", "SETSTAT /home/test/sub/inner.txt\n" },
   };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      Dirs d;
      set_sftp_program("plain", d.sub("sftp.log"));
      RemoteFixture f;
      xstring sid;
      open_mock_verified(f, "sftp", sid);
      cd_to(f, sid, "/home/test/sub");
      FileAccess::Path captured;
      assert(f.sessions.GetRemoteCwdPath(sid, &captured).ok());
      cd_to(f, sid, "/home/test");
      FsStartOptions opt;
      opt.cwd = &captured;
      MutCall c = change(f, sid, cases[i].c, cases[i].a, cases[i].b, &opt);
      CHECK_CALL(cases[i].a, c, c.done());
      xstring text;
      read_text(d.sub("sftp.log"), text);
      CHECK(strstr(text.get(), cases[i].request) != 0);
      session_is_at(f, sid, "/home/test");
      xstring id;
      ApiFsOperation done = run_list(f, sid, list_params(0, false, true), id);
      CHECK(done.state == LFTP_API_FS_DONE && find_entry(fetch_entries(f, id), "a.txt") != 0);
      if(cases[i].c != C_MMV)   // which moves it there
         CHECK(find_entry(fetch_entries(f, id), "inner.txt") == 0);
      close_session(f, sid);
   }
}

// What may not be changed when the change acts in ".../a" and the session is at ".../a/b".
// '@' stands for the given directory.
static const struct ProtectedCase {
   change_t c;
   int http;
   const char *a, *b;
} protected_cases[] = {
   { C_RM, 1, "b", 0 },
   { C_RMDIR, 0, "b", 0 },
   { C_CHMOD, 0, "b", 0 },
   { C_CHMOD_R, 0, "b", 0 },
   { C_RM_R, 1, "b", 0 },
   { C_RM_R, 1, "b/", 0 },
   { C_RM_R, 1, "./b", 0 },
   { C_RM_R, 1, ".//b/.", 0 },
   { C_RM_R, 1, "@/b", 0 },
   { C_RM_R, 1, "@//./b/", 0 },
   { C_RM_R, 1, "../a", 0 },
   { C_RM_R, 1, "@/b/../b", 0 },
   { C_MV, 1, "b", "moved" },
   { C_MRM, 1, "*", 0 },
   { C_MRM_R, 1, "*", 0 },
   { C_MRM_R, 1, "@/b*", 0 },
   { C_MMV, 1, "b*", "dest" },
};

static void with_given(const char *text, const char *given, xstring &out)
{
   if(text[0] == '@') {
      out.set(given);
      out.append(text + 1);
   } else {
      out.set(text);
   }
}

static void protected_tree(MockTree &t, const char *root)
{
   xstring p;
   p.setf("%s/a/b/keep", root);
   t.AddFile(p, "k");
   p.setf("%s/a/c/x", root);
   t.AddFile(p, "x");
   p.setf("%s/a/f1", root);
   t.AddFile(p, "1");
   p.setf("%s/a/dest", root);
   t.AddDir(p);
}

static void protected_untouched(const MockTree &t, const char *root)
{
   CHECK(t.Has(at(root, "a", "b/keep")) && t.Has(at(root, "a", "f1")) && t.Has(at(root, "a", "c/x")));
   CHECK(!t.Has(at(root, "a", "dest/b")) && !t.Has(at(root, "a", "moved")));
}

// `given_text` and `session_text` are what "cd" is told, so that "~/..." can be tried.
static void protected_run(bool http, bool verified, const char *given_text, const char *session_text,
                          const ProtectedCase &pc)
{
   const char *root = http ? "/pub" : "/home/alice";
   MockFtpServer ftp;
   MockHttpServer web;
   RemoteFixture f;
   xstring url, sid, a, b;
   if(http) {
      protected_tree(web.tree, root);
      web.EnablePropfind();   // a directory is removed only if the server says that it is empty
      f.servers.http = &web;
      http_url(web, "", "/pub/a/", url);
   } else {
      protected_tree(ftp.tree, root);
      f.servers.ftp = &ftp;
      ftp_url(ftp, "alice", "goodpass", url);
   }
   if(verified)
      open_verified(f, url, sid);
   else
      open_session(f, url, sid);
   cd_to(f, sid, given_text);
   FileAccess::Path captured;
   assert(f.sessions.GetRemoteCwdPath(sid, &captured).ok());
   cd_to(f, sid, session_text);
   FsStartOptions opt;
   opt.cwd = &captured;
   with_given(pc.a, given_text, a);
   with_given(api_nz(pc.b), given_text, b);
   MutCall c = change(f, sid, pc.c, a, pc.b ? b.get() : 0, &opt);
   if(!c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT))
      (void)fprintf(stderr, "http %d verified %d given %s session %s case %d \"%s\"\n", http, verified, given_text,
                    session_text, static_cast<int>(pc.c), a.get());
   CHECK_CALL("protected", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
   protected_untouched(http ? web.tree : ftp.tree, root);
   // a sibling of the session's directory is not protected
   c = change(f, sid, C_RM_R, "c", 0, &opt);
   CHECK_CALL("sibling", c, c.done());
   CHECK(!(http ? web.tree : ftp.tree).Has(at(root, "a", "c")));
   close_session(f, sid);
}

static void test_given_cwd_protected()
{
   for(size_t i = 0; i < sizeof(protected_cases) / sizeof(protected_cases[0]); i++) {
      const ProtectedCase &pc = protected_cases[i];
      for(int verified = 0; verified < 2; verified++) {
         protected_run(false, verified != 0, "/home/alice/a", "/home/alice/a/b", pc);
         if(pc.http)
            protected_run(true, verified != 0, "/pub/a", "/pub/a/b", pc);
      }
   }
   // "~" forms on a session that has not connected: compared once the home is known
   static const ProtectedCase few[] = {
      { C_RM_R, 0, "b", 0 },
      { C_MV, 0, "b", "moved" },
      { C_MRM_R, 0, "*", 0 },
      { C_MMV, 0, "b*", "dest" },
      { C_CHMOD_R, 0, "b", 0 },
   };
   for(size_t i = 0; i < sizeof(few) / sizeof(few[0]); i++) {
      for(int verified = 0; verified < 2; verified++) {
         protected_run(false, verified != 0, "/home/alice/a", "~/a/b", few[i]);
         protected_run(false, verified != 0, "~/a", "/home/alice/a/b", few[i]);
         protected_run(false, verified != 0, "~/a", "~/a/b", few[i]);
      }
   }
}

// The home is never told: a directory given by "~" cannot be compared, so nothing is changed.
// And on an FTP server another case of the session's directory may name it.
static void test_given_cwd_unknown_and_alias()
{
   for(int i = 0; i < 2; i++) {
      MockFtpServer srv;
      protected_tree(srv.tree, "/home/alice");
      srv.no_pwd = i == 0;
      RemoteFixture f;
      f.servers.ftp = &srv;
      xstring url, sid;
      ftp_url(srv, "alice", "goodpass", url);
      open_session(f, url, sid);
      cd_to(f, sid, "/home/alice/a");
      FileAccess::Path captured;
      assert(f.sessions.GetRemoteCwdPath(sid, &captured).ok());
      cd_to(f, sid, i == 0 ? "~/a/b" : "/home/alice/a/b");
      FsStartOptions opt;
      opt.cwd = &captured;
      static const char *const by_case[] = { "B", "/HOME/alice/a/b", "b." };
      for(size_t k = 0; k < (i == 0 ? 1 : sizeof(by_case) / sizeof(by_case[0])); k++) {
         // (a scan of a name the server does not have ends with NOT_FOUND before the check)
         MutCall c = change(f, sid, i == 0 ? C_RM_R : C_RM, i == 0 ? "b" : by_case[k], 0, &opt);
         CHECK_CALL("cannot tell", c, c.failed_with(LFTP_API_ERR_CONFLICT));
         c = change(f, sid, C_MV, i == 0 ? "b" : by_case[k], "moved", &opt);
         CHECK_CALL("cannot tell, mv", c, c.failed_with(LFTP_API_ERR_CONFLICT));
      }
      CHECK(!ftp_changed(srv));
      close_session(f, sid);
   }
   // SFTP and FISH: the same rules
   for(int verified = 0; verified < 2; verified++) {
      Dirs d;
      set_sftp_program("plain", d.sub("sftp.log"));
      RemoteFixture f;
      xstring sid;
      if(verified)
         open_mock_verified(f, "sftp", sid);
      else
         open_session(f, "sftp://test:pw@mockgiven", sid);
      cd_to(f, sid, "/home/test");
      FileAccess::Path captured;
      assert(f.sessions.GetRemoteCwdPath(sid, &captured).ok());
      cd_to(f, sid, "~/sub");
      FsStartOptions opt;
      opt.cwd = &captured;
      static const change_t ops[] = { C_RM, C_RMDIR, C_CHMOD_R, C_RM_R, C_MV };
      for(size_t k = 0; k < sizeof(ops) / sizeof(ops[0]); k++) {
         MutCall c = change(f, sid, ops[k], "sub", ops[k] == C_MV ? "moved" : 0, &opt);
         CHECK_CALL("sftp protected", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
      }
      MutCall c = change(f, sid, C_MRM_R, "*", 0, &opt);
      CHECK_CALL("sftp protected match", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
      xstring text;
      read_text(d.sub("sftp.log"), text);
      CHECK(!strstr(text.get(), "REMOVE ") && !strstr(text.get(), "RMDIR ") && !strstr(text.get(), "RENAME ")
            && !strstr(text.get(), "SETSTAT "));
      c = change(f, sid, C_RM, "a.txt", 0, &opt);
      CHECK_CALL("sftp rm beside", c, c.done());
      close_session(f, sid);
   }
   {
      Dirs d;
      assert(mkdir(d.sub("fish-root"), 0700) == 0);
      assert(mkdir(d.sub("fish-root/a"), 0700) == 0);
      assert(mkdir(d.sub("fish-root/a/b"), 0700) == 0);
      write_file(d.sub("fish-root/a/b/keep"), "k");
      xstring script, root, a, b;
      root.set(d.sub("fish-root"));
      make_fish_script(d, root, script);
      set_fish_program(script);
      RemoteFixture f;
      xstring sid;
      open_session(f, "fish://test:pw@mockgivenfish", sid);
      a.setf("%s/a", root.get());
      b.setf("%s/a/b", root.get());
      cd_to(f, sid, a);
      FileAccess::Path captured;
      assert(f.sessions.GetRemoteCwdPath(sid, &captured).ok());
      cd_to(f, sid, b);
      FsStartOptions opt;
      opt.cwd = &captured;
      MutCall c = change(f, sid, C_RM_R, "b", 0, &opt);
      CHECK_CALL("fish protected", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
      c = change(f, sid, C_MRM_R, "*", 0, &opt);
      CHECK_CALL("fish protected match", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
      CHECK(file_exists(d.sub("fish-root/a/b/keep")));
      close_session(f, sid);
   }
}

// An HTTP session opened as ".../pub/old" reads names in "/pub" and guards "/pub/old".
// A captured path keeps both; the session's own such path stays guarded.
static void test_given_cwd_http_file_form()
{
   for(int propfind = 0; propfind < 2; propfind++) {
      assert(ResMgr::Set("http:use-propfind", 0, propfind ? "yes" : "no") == 0);
      for(int captured_is_file = 0; captured_is_file < 2; captured_is_file++) {
         MockHttpServer srv;
         if(propfind)
            srv.EnablePropfind();
         srv.tree.AddFile("/pub/x", "outer");
         srv.tree.AddFile("/pub/old/x", "inner");
         srv.tree.AddDir("/other");
         RemoteFixture f;
         f.servers.http = &srv;
         xstring url, sid;
         http_url(srv, "", "/pub/old", url);
         open_session(f, url, sid);
         FileAccess::Path captured;
         if(captured_is_file) {
            assert(f.sessions.GetRemoteCwdPath(sid, &captured).ok());
            CHECK(captured.is_file);
            cd_to(f, sid, "/other");
         } else {
            captured.Set("/pub");   // the session stays at its "file" path
         }
         FsStartOptions opt;
         opt.cwd = &captured;
         MutCall c = change(f, sid, C_RM_R, "old", 0, &opt);
         CHECK_CALL("the guarded directory", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
         c = change(f, sid, C_RM_R, "/pub/old", 0, &opt);
         CHECK_CALL("the guarded directory, absolute", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
         c = change(f, sid, C_MRM_R, "o*", 0, &opt);
         CHECK_CALL("the guarded directory, matched", c, c.failed_with(LFTP_API_ERR_INVALID_ARGUMENT));
         CHECK(srv.tree.Has("/pub/old/x"));
         c = change(f, sid, C_RM, "x", 0, &opt);
         CHECK_CALL("rm x", c, c.done());
         CHECK(!srv.tree.Has("/pub/x") && srv.tree.Has("/pub/old/x"));
         close_session(f, sid);
      }
   }
   assert(ResMgr::Set("http:use-propfind", 0, "no") == 0);
}

// A session at "~" (HTTP opened without a path) does not make an unrelated target doubtful
// for good: the home is known once connected.
static void test_given_cwd_home_session()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a/f1", "1");
   RemoteFixture f;
   f.servers.http = &srv;
   xstring url, sid;
   url.setf("http://127.0.0.1:%d", srv.Port());
   open_session(f, url, sid);
   FileAccess::Path given("/pub/a");
   FsStartOptions opt;
   opt.cwd = &given;
   MutCall c = change(f, sid, C_RM, "f1", 0, &opt);
   CHECK_CALL("rm from a session at ~", c, c.done());
   CHECK(!srv.tree.Has("/pub/a/f1"));
   close_session(f, sid);
}

// a second argument that every change accepts
static const char *any_second(int op)
{
   return op == C_CHMOD || op == C_CHMOD_R ? "700" : "g";
}

static void expect_status(const ApiStatus &st, lftp_api_err_t code, const char *field)
{
   if(st.code != code || strcmp(S(st.field), field) != 0)
      (void)fprintf(stderr, "status %d \"%s\" field \"%s\", want %d \"%s\"\n", static_cast<int>(st.code),
                    S(st.message), S(st.field), static_cast<int>(code), field);
   CHECK(st.code == code && !strcmp(S(st.field), field));
}

static xarray_p<ApiFsOperation> &operation_scratch()
{
   // as entry_scratch()
   static xarray_p<ApiFsOperation> list;
   list.truncate();
   return list;
}

static void test_given_cwd_bad_path()
{
   MockFtpServer srv;
   ftp_tree(srv);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
   FileAccess::Path bad_path("/home/alice\nDELE x"), bad_url("/home/alice"), empty;
   bad_url.url.set("ftp://h/home/alice\r\nDELE x");
   for(int op = 0; op < C_COUNT; op++) {
      const change_t c = static_cast<change_t>(op);
      for(int v = 0; v < 2; v++) {
         FsStartOptions opt;
         opt.validate_only = v != 0;
         ApiFsOperation out;
         opt.cwd = &bad_path;
         expect_status(start_change(f.fs, sid, c, "f1", any_second(op), &opt, &out), LFTP_API_ERR_INVALID_ARGUMENT, "remote_cwd");
         opt.cwd = &bad_url;
         expect_status(start_change(f.fs, sid, c, "f1", any_second(op), &opt, &out), LFTP_API_ERR_INVALID_ARGUMENT, "remote_cwd");
         opt.cwd = &empty;
         expect_status(start_change(f.fs, sid, c, "f1", any_second(op), &opt, &out), LFTP_API_ERR_INVALID_ARGUMENT, "cwd");
         CHECK(!api_has(out.op_id));
      }
   }
   xarray_p<ApiFsOperation> &ops = operation_scratch();
   assert(f.fs.ListOperations(ops).ok() && ops.count() == 0);
   CHECK(srv.log.length() == 0);
   close_session(f, sid);
}

static void test_given_cwd_verifying()
{
   MockFtpServer srv;
   ftp_tree(srv);
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url;
   ftp_url(srv, "alice", "goodpass", url);
   ApiSessionOpenParams p;
   p.url_or_host.set(url);
   p.verify = true;
   ApiSessionInfo info;
   assert(f.sessions.OpenSession(p, &info).ok());
   CHECK(info.state == LFTP_API_SESSION_VERIFYING);
   FileAccess::Path captured("/x");
   expect_status(f.sessions.GetRemoteCwdPath(info.session_id, &captured), LFTP_API_ERR_CONFLICT, "session_id");
   CHECK(!captured.path);
   FileAccess::Path given("/home/alice");
   for(int op = 0; op < C_COUNT; op++) {
      for(int v = 0; v < 2; v++) {
         FsStartOptions opt;
         opt.cwd = &given;
         opt.validate_only = v != 0;
         ApiFsOperation out;
         expect_status(start_change(f.fs, info.session_id, static_cast<change_t>(op), "f1", any_second(op), &opt, &out),
                       LFTP_API_ERR_CONFLICT, "session_id");
      }
   }
   FileAccess::Path out_path;
   CHECK(f.sessions.GetRemoteCwdPath("nope", &out_path).code == LFTP_API_ERR_NOT_FOUND);
   CHECK(f.sessions.GetRemoteCwdPath(info.session_id, 0).code != LFTP_API_OK);
}

// Every change with every operand: validate-only answers as the start at that moment does.
static void validate_table(RemoteFixture &f, const char *sid, const FileAccess::Path *cwd, const xstring &server_log)
{
   xstring too_long;
   for(int i = 0; i < 5000; i++)
      too_long.append('a');
   const char *const operands[] = { "", "ftp://h/x", "a\nb", "..", "../x", "x/..", "~bob", "~bob/x", ".", "./", "/", "~",
                                    "~/x", "/home/alice", "/home", "/HOME", "b", "f1", "a b", "*", "~/*", "/*",
                                    too_long.get() };
   const int count = static_cast<int>(sizeof(operands) / sizeof(operands[0]));
   int refused = 0;
   for(int op = 0; op < C_COUNT; op++) {
      const change_t c = static_cast<change_t>(op);
      const bool two = c == C_MV || c == C_MMV || c == C_LN;
      for(int i = 0; i < count * (two ? 2 : 1); i++) {
         const char *a = operands[i % count];
         const char *b = 0;
         if(two) {
            b = "other";
            if(i >= count) {
               a = "f1";
               b = operands[i % count];
            }
         }
         FsStartOptions v;
         v.cwd = cwd;
         v.validate_only = true;
         FsStartOptions real;
         real.cwd = cwd;
         const size_t logged = server_log.length();
         ApiFsOperation validated, started;
         const ApiStatus vs = start_change(f.fs, sid, c, a, b, &v, &validated);
         CHECK(!api_has(validated.op_id) && server_log.length() == logged);
         const ApiStatus rs = start_change(f.fs, sid, c, a, b, &real, &started);
         if(vs.code != rs.code || strcmp(S(vs.field), S(rs.field)) != 0 || strcmp(S(vs.message), S(rs.message)) != 0)
            (void)fprintf(stderr, "change %d \"%.40s\" \"%.40s\": validate %d \"%s\" \"%s\", start %d \"%s\" \"%s\"\n",
                          op, a, api_nz(b), static_cast<int>(vs.code), S(vs.field), S(vs.message),
                          static_cast<int>(rs.code), S(rs.field), S(rs.message));
         CHECK(vs.code == rs.code);
         CHECK_EQ(S(vs.field), S(rs.field));
         CHECK_EQ(S(vs.message), S(rs.message));
         if(rs.ok()) {
            xstring id(S(started.op_id));
            (void)wait_op(f, id);
            assert(f.fs.ReleaseOperation(id).ok());
         } else {
            refused++;
         }
      }
      // chmod with a mode that is none
      if(c == C_CHMOD || c == C_CHMOD_R) {
         FsStartOptions v;
         v.cwd = cwd;
         v.validate_only = true;
         ApiFsOperation out;
         const ApiStatus vs = start_change(f.fs, sid, c, "f1", "nonsense", &v, &out);
         expect_status(vs, vs.code, "mode");
         CHECK(!vs.ok());
      }
   }
   CHECK(refused > 100);
}

static void test_validate_only_matches_start()
{
   for(int http = 0; http < 2; http++) {
      for(int verified = 0; verified < 2; verified++) {
         MockFtpServer ftp;
         MockHttpServer web;
         RemoteFixture f;
         xstring url, sid;
         if(http) {
            protected_tree(web.tree, "/pub");
            f.servers.http = &web;
            http_url(web, "", "/pub/a/", url);
         } else {
            protected_tree(ftp.tree, "/home/alice");
            f.servers.ftp = &ftp;
            ftp_url(ftp, "alice", "goodpass", url);
         }
         if(verified)
            open_verified(f, url, sid);
         else
            open_session(f, url, sid);
         const xstring &log = http ? web.log : ftp.log;
         validate_table(f, sid, 0, log);
         cd_to(f, sid, http ? "/pub/a" : "/home/alice/a");
         FileAccess::Path captured;
         assert(f.sessions.GetRemoteCwdPath(sid, &captured).ok());
         cd_to(f, sid, http ? "/pub/a/b" : "/home/alice/a/b");
         validate_table(f, sid, &captured, log);
         close_session(f, sid);
      }
   }
}

// An accepted operand: nothing is made, no id is used, nothing is sent, no worker is
// taken or dropped; a full service is no reason to refuse.
static void test_validate_only_makes_nothing()
{
   MockFtpServer srv;
   twin_tree(srv.tree, "/home/alice");
   RemoteFixture f;
   f.servers.ftp = &srv;
   xstring url, sid, id;
   ftp_url(srv, "alice", "goodpass", url);
   open_session(f, url, sid);
   cd_to(f, sid, "/home/alice/a");
   ApiFsOperation done = run_list(f, sid, list_params(0), id);
   CHECK(done.state == LFTP_API_FS_DONE && f.fs.IdleWorkerCount() == 1);
   assert(f.fs.ReleaseOperation(id).ok());
   const long long bytes = f.fs.ResultBytesInUse();
   const size_t logged = srv.log.length();
   FileAccess::Path given;
   assert(f.sessions.GetRemoteCwdPath(sid, &given).ok());
   FsStartOptions v;
   v.cwd = &given;
   v.validate_only = true;
   for(size_t i = 0; i < sizeof(given_cases) / sizeof(given_cases[0]); i++) {
      const GivenCase &g = given_cases[i];
      ApiFsOperation out;
      out.op_id.set("stale");
      ApiStatus st = start_change(f.fs, sid, g.c, g.a, g.b, &v, &out);
      CHECK(st.ok() && !api_has(out.op_id));
   }
   pump_n(f, 50);
   xarray_p<ApiFsOperation> &ops = operation_scratch();
   assert(f.fs.ListOperations(ops).ok() && ops.count() == 0);
   CHECK(f.fs.IdleWorkerCount() == 1 && f.fs.ResultBytesInUse() == bytes && srv.log.length() == logged);
   // the next id is the one after the list
   done = run_list(f, sid, list_params(0), id);
   CHECK_EQ(id.get(), "f2");
   assert(f.fs.ReleaseOperation(id).ok());
   // 16 running operations: a start is refused, a validation is not
   for(int i = 0; i < 16; i++) {
      ApiFsOperation op;
      assert(f.fs.StartList(sid, list_params(0, false, true), &op).ok());
   }
   ApiFsOperation out;
   CHECK(start_change(f.fs, sid, C_RM, "f1", 0, 0, &out).code == LFTP_API_ERR_RATE_LIMITED);
   for(size_t i = 0; i < sizeof(given_cases) / sizeof(given_cases[0]); i++) {
      const GivenCase &g = given_cases[i];
      CHECK(start_change(f.fs, sid, g.c, g.a, g.b, &v, &out).ok());
   }
   CHECK(srv.tree.Has("/home/alice/a/f1"));
   close_session(f, sid);
}

// ---------------------------------------------------------------------------
// session.connected and session.disconnected through the context
// ---------------------------------------------------------------------------

static const unsigned SESSION_EVENTS = API_EVENT_SESSION_CONNECTED | API_EVENT_SESSION_DISCONNECTED;

static xarray_p<ApiEvent> &event_scratch()
{
   static xarray_p<ApiEvent> list;   // see entry_scratch()
   list.truncate();
   return list;
}

// A context that records, stepped with its servers. The session events read are
// gathered as "+id;" (connected) and "-id;" (disconnected).
struct Watch {
   ApiContext ctx;
   Servers servers;
   unsigned long long cursor;
   xstring got;

   Watch() : cursor(0)
   {
      got.set("");
      CHECK(ctx.EnableEvents(API_EVENT_ALL, 0).ok());
   }
   void Step()
   {
      servers.Step();
      (void)ctx.Step();
      servers.Step();
      xarray_p<ApiEvent> &ev = event_scratch();
      unsigned long long next = 0, lost = 0;
      CHECK(ctx.Events().Read(cursor, SESSION_EVENTS, 0, ev, &next, &lost).ok() && lost == 0);
      cursor = next;
      for(int i = 0; i < ev.count(); i++)
         got.appendf("%c%s;", ev[i]->type == API_EVENT_SESSION_CONNECTED ? '+' : '-', S(ev[i]->subject_id));
      usleep(300);
   }
   void Pump(int n)
   {
      for(int i = 0; i < n; i++)
         Step();
   }
   // Steps until exactly `want` has been read since the last call that took it.
   void Until(const char *want, int line = __builtin_LINE())
   {
      for(int i = 0; i < PUMP_LIMIT && strcmp(got, want) != 0 && !strncmp(got, want, got.length()); i++)
         Step();
      Is(want, line);
   }
   void Is(const char *want, int line = __builtin_LINE())
   {
      if(strcmp(got, want) != 0) {
         (void)fprintf(stderr, "line %d: events \"%s\", expected \"%s\"\n", line, got.get(), want);
         show_logs();
         abort();
      }
      got.set("");
   }
   // One event, and nothing after it.
   void Expect(char sign, const char *sid, int line = __builtin_LINE())
   {
      xstring want;
      want.setf("%c%s;", sign, sid);
      Until(want, line);
      Pump(100);
      Is("", line);
   }
   void Quiet(int line = __builtin_LINE())
   {
      Pump(100);
      Is("", line);
   }
   void Open(const char *url, xstring &sid, bool verify)
   {
      ApiSessionOpenParams p;
      p.url_or_host.set(url);
      p.verify = verify;
      ApiSessionInfo info;
      CHECK(ctx.OpenSession(p, &info).ok());
      sid.set(S(info.session_id));
   }
   lftp_api_session_state_t Verified(const char *sid)
   {
      ApiSessionInfo info;
      for(int i = 0; i < PUMP_LIMIT; i++) {
         CHECK(ctx.Sessions().GetSession(sid, &info).ok());
         if(info.state != LFTP_API_SESSION_VERIFYING)
            return info.state;
         Step();
      }
      fail_wait("verification to end");
      return info.state;
   }
   bool OwnConnection(const char *sid)
   {
      ApiSessionInfo info;
      CHECK(ctx.Sessions().GetSession(sid, &info).ok());
      return info.is_connected;
   }
   void StartList(const char *sid, xstring &id)
   {
      ApiFsOperation op;
      CHECK(ctx.Filesystem().StartList(sid, list_params(0, false, true), &op).ok());
      id.set(S(op.op_id));
   }
   lftp_api_fs_op_state_t Wait(const char *id)
   {
      ApiFsOperation op;
      for(int i = 0; i < PUMP_LIMIT; i++) {
         CHECK(ctx.Filesystem().GetOperation(id, &op).ok());
         if(op.state != LFTP_API_FS_RUNNING) {
            CHECK(ctx.Filesystem().ReleaseOperation(id).ok());
            return op.state;
         }
         Step();
      }
      fail_wait("operation to end");
      return op.state;
   }
   void List(const char *sid)
   {
      xstring id;
      StartList(sid, id);
      CHECK(Wait(id) == LFTP_API_FS_DONE);
   }
   void StartCat(const char *sid, const char *path, xstring &id)
   {
      lftp_api_fs_cat_params_t p;
      memset(&p, 0, sizeof(p));
      p.path = path;
      ApiFsOperation op;
      CHECK(ctx.Filesystem().StartCat(sid, p, &op).ok());
      id.set(S(op.op_id));
   }
   // Until the server has read one more command that holds `needle`.
   void Reach(const MockFtpServer &srv, const char *needle, int before)
   {
      for(int i = 0; i < PUMP_LIMIT && srv.Count(needle) == before; i++)
         Step();
      CHECK(srv.Count(needle) > before);
   }
};

static void test_events_ftp_session()
{
   MockFtpServer srv;
   ftp_tree(srv);
   Watch w;
   w.servers.ftp = &srv;
   xstring url, sid, one, two;
   ftp_url(srv, "alice", "goodpass", url);
   w.Open(url, sid, true);
   w.Expect('+', sid);
   CHECK(w.Verified(sid) == LFTP_API_SESSION_READY && w.OwnConnection(sid));

   // a listing takes over the session's connection, ends and leaves it with a worker
   w.List(sid);
   w.Quiet();
   CHECK(srv.accepted == 1 && w.ctx.Filesystem().IdleWorkerCount() == 1 && !w.OwnConnection(sid));

   // an operation holds the only connection, then is paused, then has another at its side
   int lists = srv.Count("LIST");
   srv.hold_verb.set("LIST");
   w.StartList(sid, one);
   w.Reach(srv, "LIST", lists);
   w.Quiet();
   CHECK(srv.accepted == 1);
   CHECK(w.ctx.Filesystem().PauseOperation(one).ok());
   w.Quiet();
   CHECK(w.ctx.Filesystem().ResumeOperation(one).ok());
   srv.hold_verb.set("");
   w.StartList(sid, two);
   CHECK(w.Wait(two) == LFTP_API_FS_DONE);
   CHECK(srv.accepted == 2);
   w.Quiet();
   srv.Release();
   CHECK(w.Wait(one) == LFTP_API_FS_DONE);
   w.Quiet();

   // the server drops every connection, and the next listing connects again
   srv.DropAll();
   w.Expect('-', sid);
   w.List(sid);
   w.Expect('+', sid);

   CHECK(w.ctx.DisconnectIdleSession(sid, false).ok());
   w.Expect('-', sid);
   w.List(sid);
   w.Expect('+', sid);

   // a cancel closes the connection of its operation
   lists = srv.Count("LIST");
   srv.hold_verb.set("LIST");
   w.StartList(sid, one);
   w.Reach(srv, "LIST", lists);
   w.Quiet();
   CHECK(w.ctx.Filesystem().CancelOperation(one).ok());
   w.Expect('-', sid);
   srv.hold_verb.set("");
   w.List(sid);
   w.Expect('+', sid);

   // a login that is refused: the old connection goes, and no new one counts
   ApiSessionInfo info;
   CHECK(w.ctx.LoginSession(sid, "alice", "wrong", true, &info).ok());
   CHECK(w.Verified(sid) == LFTP_API_SESSION_ERROR);
   w.Expect('-', sid);
   CHECK(w.ctx.LoginSession(sid, "alice", "goodpass", true, &info).ok());
   CHECK(w.Verified(sid) == LFTP_API_SESSION_READY);
   w.Expect('+', sid);

   CHECK(w.ctx.CloseSession(sid, true).ok());
   w.Expect('-', sid);
}

static void test_events_failed_login()
{
   MockFtpServer srv;
   ftp_tree(srv);
   Watch w;
   w.servers.ftp = &srv;
   xstring url, sid, other, id;
   ftp_url(srv, "alice", "wrongpass", url);
   w.Open(url, sid, true);
   CHECK(w.Verified(sid) == LFTP_API_SESSION_ERROR);
   w.Quiet();
   // nor does an operation with that password
   w.Open(url, other, false);
   w.StartList(other, id);
   CHECK(w.Wait(id) == LFTP_API_FS_FAILED);
   w.Quiet();
   CHECK(w.ctx.CloseSession(sid, true).ok() && w.ctx.CloseSession(other, true).ok());
   w.Quiet();
}

// Sessions of one site and login share what core shares: the events follow the
// connection to the session that holds it.
static void test_events_shared_connection()
{
   MockFtpServer srv;
   ftp_tree(srv);
   Watch w;
   w.servers.ftp = &srv;
   xstring url, one, two, want;
   ftp_url(srv, "alice", "goodpass", url);
   w.Open(url, one, true);
   w.Expect('+', one);
   w.Open(url, two, false);
   w.Quiet();
   w.List(two);
   want.setf("-%s;+%s;", one.get(), two.get());
   w.Until(want);
   w.Quiet();
   CHECK(srv.accepted == 1);
   CHECK(w.ctx.CloseSession(one, true).ok());
   w.Quiet();
   CHECK(w.ctx.CloseSession(two, true).ok());
   w.Expect('-', two);
}

static void test_events_idle_disconnect()
{
   MockFtpServer srv;
   ftp_tree(srv);
   // read at the login; with QUIT the connection waits for the server
   CHECK(ResMgr::Set("net:idle", 0, "0.3") == 0 && ResMgr::Set("ftp:use-quit", 0, "no") == 0);
   {
      Watch w;
      w.servers.ftp = &srv;
      xstring url, sid, want;
      ftp_url(srv, "alice", "goodpass", url);
      w.Open(url, sid, true);
      want.setf("+%s;-%s;", sid.get(), sid.get());
      w.Until(want);
      w.Quiet();
      CHECK(srv.OpenClients() == 0);
   }
   CHECK(ResMgr::Set("net:idle", 0, static_cast<const char *>(0)) == 0);
   CHECK(ResMgr::Set("ftp:use-quit", 0, static_cast<const char *>(0)) == 0);
}

static void test_events_switched_on_and_adopted()
{
   MockFtpServer srv;
   ftp_tree(srv);
   Watch w;
   w.servers.ftp = &srv;
   w.ctx.DisableEvents();
   xstring url, sid;
   ftp_url(srv, "alice", "goodpass", url);
   w.Open(url, sid, true);
   CHECK(w.Verified(sid) == LFTP_API_SESSION_READY);
   w.Pump(50);
   // off: nothing was compared
   CHECK(w.ctx.SessionWatch().Looks() == 0 && w.ctx.Events().LastSeq() == 0);
   CHECK(w.ctx.EnableEvents(API_EVENT_JOB_CREATED | API_EVENT_SETTING_CHANGED, 0).ok());
   w.Quiet();
   CHECK(w.ctx.SessionWatch().Looks() == 0);

   // the mask begins to include the types: the level is reported
   CHECK(w.ctx.EnableEvents(API_EVENT_SESSION_DISCONNECTED, 0).ok());
   w.Quiet();
   CHECK(w.ctx.SessionWatch().Looks() > 0);
   CHECK(w.ctx.EnableEvents(SESSION_EVENTS, 0).ok());
   w.Expect('+', sid);
   // off and on again between two steps: once more
   w.ctx.DisableEvents();
   CHECK(w.ctx.EnableEvents(SESSION_EVENTS, 0).ok());
   w.Expect('+', sid);

   // into the cache while connected, and out of it again
   CHECK(w.ctx.CloseSession(sid, false).ok());
   w.Expect('-', sid);
   xarray_p<ApiCachedSessionEntry> cached;
   CHECK(w.ctx.Sessions().ListCachedSessions(cached).ok());
   char port[16];
   (void)snprintf(port, sizeof(port), "%d", srv.Port());
   int index = -1;
   for(int i = 0; i < cached.count(); i++) {
      if(!strcmp(S(cached[i]->port), port))
         index = cached[i]->pool_index;
   }
   CHECK(index >= 0);
   ApiSessionInfo info;
   CHECK(w.ctx.AdoptCachedSession(index, &info).ok());
   w.Expect('+', S(info.session_id));
   CHECK(w.ctx.CloseSession(info.session_id, true).ok());
   w.Expect('-', S(info.session_id));
   FileAccess::cache->Flush();
}

static void test_events_http_session()
{
   MockHttpServer srv;
   srv.tree.AddFile("/pub/a.txt", "hello");
   Watch w;
   w.servers.http = &srv;
   xstring url, sid, id;
   http_url(srv, "", "/pub/", url);
   w.Open(url, sid, false);
   w.Quiet();                  // nothing has connected yet
   // a request that the server holds: the socket stays open
   srv.HoldMethod("GET ");
   w.StartCat(sid, "a.txt", id);
   w.Expect('+', sid);
   // the server drops it
   srv.DropAll();
   w.Expect('-', sid);
   CHECK(w.Wait(id) == LFTP_API_FS_FAILED);    // one try only (net:max-retries)
   w.Quiet();
   w.StartCat(sid, "a.txt", id);
   w.Expect('+', sid);
   CHECK(w.ctx.CloseSession(sid, true).ok());
   w.Expect('-', sid);
   FileAccess::cache->Flush();
}

// SFTP, and a file: session beside it, which has no events.
static void test_events_sftp_session()
{
   Dirs d;
   // (fd 3 keeps its output open: a shell may replace itself with "cat")
   write_file(d.sub("silent.sh"), "#!/bin/sh\nexec cat 3>&1 >/dev/null\n");
   CHECK(chmod(d.sub("silent.sh"), 0700) == 0);
   CHECK(ResMgr::Set("sftp:connect-program", 0, d.sub("silent.sh")) == 0);
   Watch w;
   CHECK(w.ctx.AddAllowedLocalDir(d.root).ok());
   xstring url, local, silent, sid;
   url.setf("file://%s", d.root.get());
   w.Open(url, local, false);
   w.List(local);

   // the program runs and the other side says nothing: a connection in the making
   w.Open("sftp://test:pw@mockevents1", silent, true);
   w.Pump(300);
   CHECK(w.OwnConnection(silent));
   w.Is("");
   CHECK(w.ctx.CloseSession(silent, true).ok());
   w.Quiet();

   set_sftp_program("plain", d.sub("sftp.log"));
   w.Open("sftp://test:pw@mockevents2", sid, true);
   w.Expect('+', sid);
   w.List(sid);
   w.Quiet();
   CHECK(w.ctx.CloseSession(sid, true).ok());
   w.Expect('-', sid);
   CHECK(w.ctx.CloseSession(local, true).ok());
   w.Quiet();
}

int main(int argc, char **argv)
{
   private_home(argv);
   if(argc >= 3 && !strcmp(argv[1], "--mock-sftp"))
      return mock_sftp_main(argv[2]);
   if(argc >= 2 && !strcmp(argv[1], "--split-marker"))
      return split_marker_main();
   // `api-fs-remote NAME` runs only the test NAME
   if(argc >= 2 && strncmp(argv[1], "--", 2) != 0)
      g_only = argv[1];
   static char fallback_prog[] = "api-fs-remote";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   if(!realpath(argc > 0 ? argv[0] : fallback_prog, g_self))
      abort();
   FileAccess::ClassInit();
   // Never touch ~/.local/share/lftp/bookmarks from unit tests.
   assert(ResMgr::Set("bmk:auto-sync", 0, "no") == 0);
   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:timeout", 0, "20");
   (void)ResMgr::Set("ftp:ssl-allow", 0, "no");
   (void)ResMgr::Set("ftp:use-feat", 0, "no");
   if(getenv("API_FS_REMOTE_LOG"))   // lftp's own log on stderr, for work on a failing test
      (void)ResMgr::Set("log:enabled", 0, "yes");
   RUN(test_sftp_open_and_list);
   RUN(test_fish_open_and_list);
   RUN(test_ftp_list);
   RUN(test_ftp_error_hides_the_password);
   RUN(test_connection_reuse);
   RUN(test_context_releases_workers);
   RUN(test_no_worker_for_a_closed_session);
   RUN(test_remove_tags_length);
   RUN(test_http_list);
   RUN(test_http_redirect_stays_data);
   RUN(test_http_redirect_merge_keeps_type);
   RUN(test_http_redirect_default_port);
   RUN(test_destroy_during_redirect);
   RUN(test_http_credentials_end_with_the_session);
   RUN(test_hostile_names_stay_data);
   RUN(test_access_error_mapping);
   RUN(test_remote_lifecycle);
   RUN(test_fish_missing_path_replies);
   RUN(test_tilde_names_list_again);
   RUN(test_hidden_ftp_file);
   RUN(test_access_errors);
   RUN(test_sftp_lifecycle);
   RUN(test_fish_lifecycle);
   RUN(test_ftp_find_du_glob);
   RUN(test_hostile_tree);
   RUN(test_hostile_directory_is_not_opened);
   RUN(test_glob_missing_base_everywhere);
   RUN(test_remote_walk_limits);
   RUN(test_remote_walk_refresh);
   RUN(test_ftp_cat);
   RUN(test_cat_lifecycle);
   RUN(test_cat_reuses_the_connection);
   RUN(test_http_cat);
   RUN(test_sftp_cat);
   RUN(test_http_propfind_tilde_name);
   RUN(test_http_dot_in_missing_tilde_dir);
   RUN(test_http_home_cookie);
   RUN(test_http_propfind_bad_body);
   RUN(test_http_propfind_error_branch);
   RUN(test_sftp_dirlist_session_closed);
   RUN(test_ftp_mutations);
   RUN(test_ftp_no_command_injection);
   RUN(test_tilde_leaf);
   RUN(test_home_is_protected);
   RUN(test_ftp_home_aliases);
   RUN(test_mv_target_absent);
   RUN(test_remote_mv_existing_target);
   RUN(test_ftp_ln_with_spaces);
   RUN(test_sftp_mutations);
   RUN(test_sftp_overwrite);
   RUN(test_fish_mutations);
   RUN(test_fish_no_command_injection);
   RUN(test_http_mutations);
   RUN(test_http_delete_is_not_recursive);
   RUN(test_http_index_is_a_hint);
   RUN(test_http_change_reports_server_error);
   RUN(test_http_mv_hidden_target);
   RUN(test_http_move_bytes);
   RUN(test_http_rm_unlisted_collection_message);
   RUN(test_remote_chmod_refuses_symlinks);
   RUN(test_ftp_chmod_leading_space);
   RUN(test_remote_ln_keeps_link_text);
   RUN(test_mkdir_parents_types);
   RUN(test_hidden_links_are_not_changed);
   RUN(test_fish_refused_parent_listing);
   RUN(test_change_counted_before_timeout);
   RUN(test_ftp_recursive_rm);
   RUN(test_ftp_recursive_refusals);
   RUN(test_ftp_rejected_lines);
   RUN(test_ftp_rejected_lines_single_chmod);
   RUN(test_ftp_rejected_lines_named_entry);
   RUN(test_ftp_recursive_protects_the_home);
   RUN(test_ftp_mmv);
   RUN(test_sftp_recursive);
   RUN(test_sftp_pattern_over_a_refused_directory);
   RUN(test_fish_recursive);
   RUN(test_fish_recursive_hidden_and_indented);
   RUN(test_fish_forged_directory_line);
   RUN(test_fish_server_refuses_linked_directories);
   RUN(test_fish_chmod_never_follows);
   RUN(test_fish_end_marker);
   RUN(test_fish_end_marker_whatever_setting);
   RUN(test_fish_cut_listing_is_an_error);
   RUN(test_fish_dropped_listing);
   RUN(test_fish_dropped_cd);
   RUN(test_fish_dropped_cd_of_one_path);
   RUN(test_fish_missing_directory);
   RUN(test_fish_dropped_listing_error_codes);
   RUN(test_fish_guard_controls);
   RUN(test_fish_marked_listing_waits);
   RUN(test_listed_duplicates_are_marked);
   RUN(test_special_lines_stay_beside);
   RUN(test_fish_special_files);
   RUN(test_fish_special_reply);
   RUN(test_sftp_special_files);
   RUN(test_ftp_special_files);
   RUN(test_ftp_hidden_target_without_mdtm);
   RUN(test_fish_target_appears);
   RUN(test_fish_forged_target_line);
   RUN(test_fish_forged_special_line);
   RUN(test_ftp_forged_listing_line);
   RUN(test_ftp_newline_target_link);
   RUN(test_ftp_arrow_end_link);
   RUN(test_http_recursive);
   RUN(test_http_recursive_keeps_the_unlisted);
   RUN(test_http_rmdir_old_answer);
   RUN(test_http_rmdir_after_cut_info);
   RUN(test_http_rmdir_taken_over);
   RUN(test_http_rm_question_errors);
   RUN(test_http_rm_old_answer);
   RUN(test_http_remove_late_answer);
   RUN(test_http_remove_late_always);
   RUN(test_http_remove_absent);
   RUN(test_http_remove_only_if_cached);
   RUN(test_http_remove_answer_from_the_future);
   RUN(test_http_remove_after_416_info);
   RUN(test_recursive_lifecycle);
   RUN(test_ftp_file_as_parent);
   RUN(test_sftp_file_as_parent);
   RUN(test_fish_file_as_parent);
   RUN(test_ftp_quoted_tilde);
   RUN(test_ftp_directories_named_tilde);
   RUN(test_ftp_url_cwd_names_tilde);
   RUN(test_sftp_directories_named_tilde);
   RUN(test_fish_directories_named_tilde);
   RUN(test_http_mmv_redirect);
   RUN(test_ftp_bare_tilde_mv_source);
   RUN(test_ftp_bare_tilde_mv_source_below);
   RUN(test_ftp_bare_tilde_mv_target);
   RUN(test_ftp_bare_tilde_mmv);
   RUN(test_ftp_bare_tilde_ln_source);
   RUN(test_ftp_bare_tilde_ln_path);
   RUN(test_ftp_bare_tilde_mkdir);
   RUN(test_ftp_bare_tilde_mkdir_parents);
   RUN(test_ftp_bare_tilde_others);
   RUN(test_sftp_absolute_tilde_operands);
   RUN(test_fish_absolute_tilde_operands);
   RUN(test_http_absolute_tilde_operands);
   RUN(test_http_tilde_root_rm);
   RUN(test_http_tilde_root_mv);
   RUN(test_http_tilde_root_mkdir);
   RUN(test_http_tilde_root_read);
   RUN(test_http_tilde_root_message);
   RUN(test_http_tilde_root_walk);
   RUN(test_http_propfind_no_self_entry);
   RUN(test_http_tilde_root_mmv_target);
   RUN(test_http_tilde_root_file_cwd);
   RUN(test_http_tilde_root_url_cwd);
   RUN(test_http_tilde_allowed);
   RUN(test_hftp_tilde_root);
   RUN(test_http_rename_target_mv);
   RUN(test_http_rename_target_mmv);
   RUN(test_http_rename_target_tilde_cwd);
   RUN(test_http_rename_target_login);
   RUN(test_http_file_cwd_meaning);
   RUN(test_http_file_cwd_becomes_dir);
   RUN(test_http_own_dir_refused);
   RUN(test_http_own_dir_tilde_patterns);
   RUN(test_http_own_dir_controls);
   RUN(test_http_propfind_home_dir);
   RUN(test_http_propfind_cd_home_rm);
   RUN(test_given_cwd_ftp_and_http);
   RUN(test_given_cwd_fish);
   RUN(test_given_cwd_sftp);
   RUN(test_given_cwd_protected);
   RUN(test_given_cwd_unknown_and_alias);
   RUN(test_given_cwd_http_file_form);
   RUN(test_given_cwd_home_session);
   RUN(test_given_cwd_bad_path);
   RUN(test_given_cwd_verifying);
   RUN(test_validate_only_matches_start);
   RUN(test_validate_only_makes_nothing);
   RUN(test_pause_ftp_recursive_rm);
   RUN(test_pause_ftp_failed_change);
   RUN(test_pause_ftp_other_session_in_flight);
   RUN(test_pause_ftp_other_session_between_items);
   RUN(test_pause_ftp_idle_connection_closed);
   RUN(test_pause_ftp_clock);
   RUN(test_pause_ftp_dropped_connection);
   RUN(test_pause_ftp_lifecycle);
   RUN(test_pause_ftp_listing);
   RUN(test_pause_ftp_cat);
   RUN(test_pause_ftp_cat_cancelled);
   RUN(test_pause_ftp_cat_taken_over);
   RUN(test_pause_http_mkdir_parents);
   RUN(test_pause_sftp_rm);
   RUN(test_pause_sftp_stalled);
   RUN(test_pause_fish_rm);
   RUN(test_events_ftp_session);
   RUN(test_events_failed_login);
   RUN(test_events_shared_connection);
   RUN(test_events_idle_disconnect);
   RUN(test_events_switched_on_and_adopted);
   RUN(test_events_http_session);
   RUN(test_events_sftp_session);
   return 0;
}
