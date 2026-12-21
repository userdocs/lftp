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
#include <unistd.h>
#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/BookmarkAliasCacheService.h"
#include "api/FilesystemService.h"
#include "api/SessionSlotService.h"
#include "FileAccess.h"
#include "GetFileInfo.h"
#include "HttpAuth.h"
#include "LsCache.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "bookmark.h"
#include "misc.h"
#include "url.h"
#include "xarray.h"
#include "xstring.h"
#include "api-mock-ftp.h"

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
   done = run_list(f, sid, list_params("sub"), id);
   CHECK(done.state == LFTP_API_FS_DONE && done.entry_count == 1);
   CHECK(!strcmp(S(fetch_entries(f, id)[0]->path), "sub/inner"));
   done = run_list(f, sid, list_params("nope"), id);
   CHECK(done.state == LFTP_API_FS_FAILED && done.error_code == LFTP_API_ERR_NOT_FOUND);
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
      p.limits.timeout_ms = 300;
   ApiFsOperation op;
   assert(f->fs.StartList(sid, p, &op).ok());
   id.set(S(op.op_id));
   wait_http_log(*f, srv, "HEAD /sub/");
   pump_n(*f, 20);
   assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING);
   if(how == 0) {
      assert(f->sessions.CloseSession(sid, true).ok());
      f->fs.ReleaseSession(sid, true);
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
   } else if(how == 1) {
      op = wait_op(*f, id);
      CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT);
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
   CHECK(done.state == LFTP_API_FS_FAILED);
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
   open_verified(f, "sftp://test:pw@mocksftp", sid);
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
   open_verified(f, "fish://test:pw@mockfish", sid);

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
      open_verified(f, "sftp://test:pw@mocksftp", sid);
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
      // and a client operand with a newline is refused before anything starts
      ApiFsOperation none;
      CHECK(f.fs.StartList(sid, list_params("a\nDELE victim"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(S(none.op_id)[0] == 0);
   }
   xstring text;
   read_text(d.sub("sftp.log"), text);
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
      xarray_p<ApiFsEntry> &list = fetch_entries(f, id);
      // lftp's "ls -l" parser drops a name with a slash; if it ever passes one on,
      // it must be data that cannot be used as an operand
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
      open_verified(f, "fish://test:pw@mockfish", sid);
      ApiFsOperation none;
      CHECK(f.fs.StartList(sid, list_params("a\nrm victim"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK(f.fs.StartList(sid, list_params("x;rm victim\n"), &none).code == LFTP_API_ERR_INVALID_ARGUMENT);
      pump_n(f, 50);
      struct stat st;
      CHECK(stat(d.sub("fish-root/victim"), &st) == 0);
   }
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

// how: 0 close the session, 1 destroy the context, 2 cancel, 3 time out.
// stall_login: the server never answers PASS; else it never sends the listing.
static void lifecycle_case(int how, bool stall_login)
{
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
      p.limits.timeout_ms = 400;
   ApiFsOperation op;
   assert(f->fs.StartList(sid, p, &op).ok());
   id.set(S(op.op_id));
   wait_log(*f, srv, stall_login ? "PASS " : "LIST");
   pump_n(*f, 30);
   assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_RUNNING);

   if(how == 0) {
      assert(f->sessions.CloseSession(sid, true).ok());
      f->fs.ReleaseSession(sid, true);
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
   } else if(how == 2) {
      assert(f->fs.CancelOperation(id).ok());
      assert(f->fs.GetOperation(id, &op).ok() && op.state == LFTP_API_FS_CANCELLED);
   } else if(how == 3) {
      op = wait_op(*f, id);
      CHECK(op.state == LFTP_API_FS_FAILED && op.error_code == LFTP_API_ERR_TIMEOUT);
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

int main(int argc, char **argv)
{
   if(argc >= 3 && !strcmp(argv[1], "--mock-sftp"))
      return mock_sftp_main(argv[2]);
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
   test_sftp_open_and_list();
   test_fish_open_and_list();
   test_ftp_list();
   test_ftp_error_hides_the_password();
   test_connection_reuse();
   test_remove_tags_length();
   test_http_list();
   test_http_redirect_stays_data();
   test_http_redirect_default_port();
   test_destroy_during_redirect();
   test_http_credentials_end_with_the_session();
   test_hostile_names_stay_data();
   test_remote_lifecycle();
   return 0;
}
