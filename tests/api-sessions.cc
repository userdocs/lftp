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
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/BookmarkAliasCacheService.h"
#include "api/SessionSlotService.h"
#include "ConnectionSlot.h"
#include "FileAccess.h"
#include "GetFileInfo.h"
#include "LsCache.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "url.h"
#include "bookmark.h"
#include "api-mock-ftp.h"
#include "private-home.h"

char *program_name;

using namespace lftp_api;

static const char *S(const xstring_c &s)
{
   return s.get() ? s.get() : "";
}


// like assert(!strcmp(a, b)) but shows both values when it fails
#define CHECK_EQ(actual, expected) \
   do { \
      const char *a_ = (actual); \
      const char *b_ = (expected); \
      if(strcmp(a_, b_) != 0) { \
         (void)fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\nserver log:\n%s\n", __FILE__, __LINE__, a_, b_, \
                 g_mock_log && g_mock_log->get() ? g_mock_log->get() : "(none)"); \
         abort(); \
      } \
   } while(0)

static xarray_p<ApiSessionInfo> &scratch_session_list()
{
   // Function-local static: clang-analyzer reports a false VirtualCall positive
   // when a populated local xarray_p is destroyed (see api-bookmarks-cache.cc).
   static xarray_p<ApiSessionInfo> list;
   list.truncate();
   return list;
}

static ApiStatus open_url(SessionSlotService &svc, const char *url, ApiSessionInfo *out = 0)
{
   ApiSessionOpenParams p;
   p.url_or_host.set(url);
   return svc.OpenSession(p, out);
}

static ApiStatus open_proto(SessionSlotService &svc, const char *proto, const char *url, ApiSessionInfo *out = 0)
{
   ApiSessionOpenParams p;
   p.proto.set(proto);
   p.url_or_host.set(url);
   return svc.OpenSession(p, out);
}

static ApiStatus open_user(SessionSlotService &svc, const char *url, const char *user, const char *pass,
                           ApiSessionInfo *out = 0)
{
   ApiSessionOpenParams p;
   p.url_or_host.set(url);
   p.user.set(user);
   if(pass) {
      p.password.set(pass);
      p.has_password = true;
   }
   return svc.OpenSession(p, out);
}

static int session_count(SessionSlotService &svc)
{
   xarray_p<ApiSessionInfo> &list = scratch_session_list();
   assert(svc.ListSessions(list).ok());
   return list.count();
}

static bool info_contains(const ApiSessionInfo &i, const char *needle)
{
   return strstr(S(i.session_id), needle) || strstr(S(i.proto), needle) || strstr(S(i.host), needle)
       || strstr(S(i.port), needle) || strstr(S(i.user), needle) || strstr(S(i.connect_url), needle)
       || strstr(S(i.remote_cwd), needle) || strstr(S(i.local_cwd), needle)
       || strstr(S(i.slot_name), needle) || strstr(S(i.last_error), needle);
}

static bool status_contains(const ApiStatus &st, const char *needle)
{
   return strstr(S(st.message), needle) || strstr(S(st.field), needle);
}

static void write_file(const char *path, const char *content)
{
   FILE *f = fopen(path, "w");
   assert(f != 0);
   if(fputs(content, f) < 0 || fclose(f) != 0)
      abort();
}

struct Sandbox {
   xstring root;   // canonical
   Sandbox()
   {
      char tmpl[] = "/tmp/lftp-api-sess-XXXXXX";
      char *dir = mkdtemp(tmpl);
      assert(dir != 0);
      char *canon = realpath(dir, 0);
      assert(canon != 0);
      root.set(canon);
      free(canon);
      assert(mkdir(sub("dir_a"), 0700) == 0);
      assert(mkdir(sub("dir_a/sub"), 0700) == 0);
      assert(mkdir(sub("dir_b"), 0700) == 0);
      write_file(sub("plain.txt"), "x\n");
   }
   ~Sandbox() { private_home_remove_tree(root); }
   const char *sub(const char *rel) const
   {
      return xstring::get_tmp(root.get()).append('/').append(rel).get();
   }
};

static void expect_cwd_unchanged(const char *before)
{
   char *now = getcwd(0, 0);
   assert(now != 0);
   assert(!strcmp(now, before));
   free(now);
}

static void test_file_session_and_lcd_confinement()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);

   char *cwd_before = getcwd(0, 0);
   assert(cwd_before != 0);
   assert(strcmp(cwd_before, sb.root.get()) != 0);

   ApiSessionInfo info;
   assert(open_url(svc, "ftp://127.0.0.1:2121", &info).ok());
   assert(!strcmp(S(info.session_id), "s1"));
   assert(!strcmp(S(info.proto), "ftp"));
   assert(!strcmp(S(info.host), "127.0.0.1"));
   assert(!strcmp(S(info.port), "2121"));
   CHECK_EQ(S(info.user), "");
   assert(!info.has_password);
   CHECK_EQ(S(info.remote_cwd), "~");
   CHECK_EQ(S(info.connect_url), "ftp://127.0.0.1:2121");
   assert(!strcmp(S(info.local_cwd), sb.root.get()));   // not the unconfined process cwd
   assert(!strcmp(S(info.slot_name), ""));
   assert(!info.is_connected);
   assert(info.state == LFTP_API_SESSION_READY);
   assert(info.last_error_code == LFTP_API_OK);
   assert(!strcmp(S(info.last_error), ""));
   const char *id = info.session_id.get();

   // lcd: relative to the session's local_cwd, absolute inside the sandbox
   ApiSessionInfo li;
   assert(svc.SetLocalDir(id, "dir_a/sub", &li).ok());
   assert(!strcmp(S(li.local_cwd), sb.sub("dir_a/sub")));
   expect_cwd_unchanged(cwd_before);
   assert(svc.SetLocalDir(id, sb.sub("dir_b"), &li).ok());
   assert(!strcmp(S(li.local_cwd), sb.sub("dir_b")));
   expect_cwd_unchanged(cwd_before);

   // every refusal leaves local_cwd untouched and does not fill the output
   ApiSessionInfo untouched;
   assert(svc.SetLocalDir(id, "..", &untouched).code == LFTP_API_ERR_POLICY_DENIED);
   assert(untouched.session_id.get() == 0);
   assert(svc.SetLocalDir(id, "../dir_a", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetLocalDir(id, "/etc", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetLocalDir(id, "missing_dir", 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.SetLocalDir(id, "", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetLocalDir(id, 0, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetLocalDir(id, "dir_a\n", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetLocalDir(id, "dir_a%00", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   xstring_c lc;
   assert(svc.GetSessionLocalCwd(id, &lc).ok());
   assert(!strcmp(S(lc), sb.sub("dir_b")));

   assert(svc.SetLocalDir(id, sb.root.get(), 0).ok());
   assert(svc.SetLocalDir(id, "plain.txt", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetLocalDir(id, "plain.txt/x", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetLocalDir("s999", "dir_a", 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.SetLocalDir(0, "dir_a", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

   // a symlink that leaves the sandbox is refused (policy canonicalises)
   assert(symlink("/etc", sb.sub("escape")) == 0);
   assert(svc.SetLocalDir(id, "escape", 0).code == LFTP_API_ERR_POLICY_DENIED);

   // "~" goes through $HOME and the same confinement
   char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : 0;
   assert(setenv("HOME", "/etc", 1) == 0);
   assert(svc.SetLocalDir(id, "~", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetLocalDir(id, "~/ssl", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(setenv("HOME", sb.sub("dir_a"), 1) == 0);
   assert(svc.SetLocalDir(id, "~/sub", &li).ok());
   assert(!strcmp(S(li.local_cwd), sb.sub("dir_a/sub")));
   assert(svc.SetLocalDir(id, "~", &li).ok());
   assert(!strcmp(S(li.local_cwd), sb.sub("dir_a")));
   assert(unsetenv("HOME") == 0);
   assert(svc.SetLocalDir(id, "~", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   if(old_home) {
      assert(setenv("HOME", old_home, 1) == 0);
      free(old_home);
   }
   expect_cwd_unchanged(cwd_before);

   // file: sessions
   assert(svc.SetLocalDir(id, sb.root.get(), 0).ok());
   ApiSessionInfo fi;
   assert(open_url(svc, "file://", &fi).ok());
   assert(!strcmp(S(fi.proto), "file"));
   assert(!strcmp(S(fi.remote_cwd), sb.root.get()));
   assert(!strcmp(S(fi.local_cwd), sb.root.get()));
   assert(!strncmp(S(fi.connect_url), "file:", 5));
   assert(fi.state == LFTP_API_SESSION_READY);
   FileAccess *fa = 0;
   assert(svc.BorrowSessionFileAccess(fi.session_id, &fa).ok());
   assert(fa != 0 && !strcmp(fa->GetProto(), "file"));
   assert(!strcmp(fa->GetCwd().path.get(), sb.root.get()));
   expect_cwd_unchanged(cwd_before);
   assert(svc.CloseSession(fi.session_id, true).ok());
   assert(svc.CloseSession(fi.session_id, true).code == LFTP_API_ERR_NOT_FOUND);

   ApiSessionOpenParams fp;
   fp.proto.set("file");
   assert(svc.OpenSession(fp, &fi).ok());
   assert(!strcmp(S(fi.remote_cwd), sb.root.get()));
   assert(svc.CloseSession(fi.session_id, false).ok());   // never pooled
   fp.url_or_host.set("localhost");
   assert(svc.OpenSession(fp, &fi).ok());
   assert(svc.CloseSession(fi.session_id, false).ok());
   fp.url_or_host.set("evilhost");
   assert(svc.OpenSession(fp, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   for(int n = 0; n < SessionPool::PoolCapacity(); n++) {
      const FileAccess *pooled = SessionPool::PeekSession(n);
      assert(!pooled || strcmp(pooled->GetProto(), "file") != 0);
   }

   xstring u;
   u.setf("file://%s", sb.sub("dir_a/sub"));
   assert(open_url(svc, u, &fi).ok());
   assert(!strcmp(S(fi.remote_cwd), sb.sub("dir_a/sub")));
   assert(svc.CloseSession(fi.session_id, true).ok());
   u.setf("file:%s", sb.sub("dir_b"));
   assert(open_url(svc, u, &fi).ok());
   assert(!strcmp(S(fi.remote_cwd), sb.sub("dir_b")));
   assert(svc.CloseSession(fi.session_id, true).ok());
   u.setf("file://localhost%s", sb.sub("dir_b"));
   assert(open_url(svc, u, &fi).ok());
   assert(svc.CloseSession(fi.session_id, true).ok());
   u.setf("FILE://%s", sb.sub("dir_b"));
   assert(open_url(svc, u, &fi).ok());
   assert(!strcmp(S(fi.proto), "file"));
   assert(svc.CloseSession(fi.session_id, true).ok());

   int before = session_count(svc);
   assert(open_url(svc, "file:///etc", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "file:///", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "file:///tmp", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "file:///etc/../tmp", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "file://remotehost/tmp", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "file://alice:pw@localhost/tmp", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "file://localhost:21/tmp", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "file:relative/dir", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   u.setf("file://%s/plain.txt", sb.root.get());
   assert(open_url(svc, u, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   u.setf("file://%s/missing", sb.root.get());
   assert(open_url(svc, u, 0).code == LFTP_API_ERR_NOT_FOUND);
   u.setf("file://%s/dir_a%%00", sb.root.get());
   assert(open_url(svc, u, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_user(svc, "file://", "alice", "pw", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   {
      ApiSessionOpenParams p;
      p.url_or_host.set("file://");
      p.anonymous = true;
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      p.anonymous = false;
      p.port.set("21");
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   assert(session_count(svc) == before);   // failed opens leave nothing behind

   // a policy without any allowed local directory cannot open a default file: session
   {
      ApiPolicy empty_policy;
      assert(empty_policy.ClearAllowedLocalDirs().ok());
      empty_policy.Seal();
      BookmarkAliasCacheService bm2(empty_policy);
      SessionSlotService svc2(empty_policy, bm2);
      assert(open_url(svc2, "file://", 0).code == LFTP_API_ERR_POLICY_DENIED);
      ApiSessionInfo e;
      assert(open_url(svc2, "ftp://127.0.0.1", &e).ok());
      assert(!strcmp(S(e.local_cwd), ""));
      assert(svc2.SetLocalDir(e.session_id, "dir_a", 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(svc2.SetLocalDir(e.session_id, sb.root.get(), 0).code == LFTP_API_ERR_POLICY_DENIED);
   }

   assert(svc.CloseSession(id, true).ok());
   expect_cwd_unchanged(cwd_before);
   free(cwd_before);
}

// Without a folder the program added, every local path is refused and the message
// says which call adds one. Remote sessions work.
static void test_no_folder_until_one_is_added()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   static const char *const local[] = { "file://", "file:///tmp", "file:///" };
   for(size_t i = 0; i < sizeof(local) / sizeof(local[0]); i++) {
      const ApiStatus st = open_url(svc, local[i], 0);
      if(st.code != LFTP_API_ERR_POLICY_DENIED)
         (void)fprintf(stderr, "%s: %d %s\n", local[i], static_cast<int>(st.code), S(st.message));
      assert(st.code == LFTP_API_ERR_POLICY_DENIED);
      assert(strstr(st.message, "lftp_api_policy_add_allowed_local_dir") != 0);
   }
   assert(session_count(svc) == 0);
   ApiSessionInfo info;
   assert(open_url(svc, "ftp://127.0.0.1", &info).ok());
   assert(!strcmp(S(info.local_cwd), ""));
   static const char *const dirs[] = { "sub", "/tmp", "~", "." };
   for(size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
      const ApiStatus st = svc.SetLocalDir(info.session_id, dirs[i], 0);
      assert(st.code == LFTP_API_ERR_POLICY_DENIED);
      assert(strstr(st.message, "lftp_api_policy_add_allowed_local_dir") != 0);
   }
   assert(svc.CloseSession(info.session_id, true).ok());
}

static void test_protocol_auth_netrc_bookmark_and_redaction_guards()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   assert(ResMgr::Set("bmk:auto-sync", 0, "no") == 0);

   // protocol allowlist and syntax (dlopen path traversal)
   assert(open_proto(svc, "../../../../tmp/evil", "127.0.0.1", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_proto(svc, "gopher", "127.0.0.1", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "gopher://127.0.0.1", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "ev.il://127.0.0.1", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "../../tmp/evil://127.0.0.1", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "h/x://y", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "bm://mirror", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "bm:mirror", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "slot://main", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "slot:main", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_proto(svc, "bm", "mirror", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "ftp://127.0.0.1", 0).ok());   // sanity: the allowlist is not blanket
   {
      // bm:/slot: stay refused even when the allowlist names them
      ApiPolicy lax;
      assert(lax.AddAllowedProtocol("bm").ok());
      assert(lax.AddAllowedProtocol("slot").ok());
      lax.Seal();
      BookmarkAliasCacheService bm2(lax);
      SessionSlotService svc2(lax, bm2);
      assert(open_url(svc2, "bm://mirror", 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(open_url(svc2, "slot://main/x", 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(open_proto(svc2, "slot", "main", 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(open_url(svc2, "BM:mirror", 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(session_count(svc2) == 0);
   }
   {
      ApiPolicy no_ftp;
      assert(no_ftp.ClearAllowedProtocols().ok());
      assert(no_ftp.AddAllowedProtocol("http").ok());
      no_ftp.Seal();
      BookmarkAliasCacheService bm3(no_ftp);
      SessionSlotService svc3(no_ftp, bm3);
      assert(open_url(svc3, "127.0.0.1", 0).code == LFTP_API_ERR_POLICY_DENIED);   // default ftp is not allowed
      assert(open_url(svc3, "ftp://127.0.0.1", 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(open_proto(svc3, "http", "127.0.0.1", 0).ok());
   }

   // scheme and proto parameter: case folding and mismatch
   ApiSessionInfo info;
   assert(open_url(svc, "FTP://127.0.0.1:2121/pub", &info).ok());
   assert(!strcmp(S(info.proto), "ftp"));
   CHECK_EQ(S(info.remote_cwd), "~/pub");
   assert(open_proto(svc, "FTP", "ftp://127.0.0.1", 0).ok());
   assert(open_proto(svc, "sftp", "ftp://127.0.0.1", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_proto(svc, "http", "127.0.0.1:8080", &info).ok());
   assert(!strcmp(S(info.proto), "http"));
   assert(!strcmp(S(info.port), "8080"));
   assert(open_url(svc, "127.0.0.1:2121", &info).ok());
   assert(!strcmp(S(info.proto), "ftp"));   // cmd:default-protocol is not consulted
   assert(!strcmp(S(info.port), "2121"));
   assert(open_url(svc, "[::1]", &info).ok());   // a legal host that is not a legal bookmark name
   assert(!strcmp(S(info.host), "::1"));
   assert(open_url(svc, "ftp://[::1]:2121/x", &info).ok());
   assert(!strcmp(S(info.host), "::1"));
   assert(open_url(svc, "", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, 0, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

   // hosts and ports
   assert(open_url(svc, "ftp://-oProxyCommand=x/", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "sftp://%2DoProxyCommand/", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "ftp://ho%20st/", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "ftp:///x", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "ftp://127.0.0.1:0", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "ftp://127.0.0.1:65536", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "ftp://127.0.0.1:12x", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "ftp://127.0.0.1:65535", &info).ok());
   assert(!strcmp(S(info.port), "65535"));
   {
      ApiSessionOpenParams p;
      p.url_or_host.set("ftp://127.0.0.1:2121/pub");
      p.port.set("99999");
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      p.port.set("21\n");
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      p.port.set("2222");
      assert(svc.OpenSession(p, &info).ok());   // explicit params override the URL
      assert(!strcmp(S(info.port), "2222"));
   }

   // control characters, raw and percent-encoded, in every text input
   const char *bad_urls[] = {
      "ftp://127.0.0.1/a\r\nUSER root", "ftp://127.0.0.1/a%0d%0aUSER%20x", "ftp://127.0.0.1/a%00b",
      "ftp://127.0.0.1/a%0Ab", "ftp://127.0.0.1/a%7fb", "ftp://127.0.0.1/a\x01", "ftp://alice%0d@127.0.0.1/",
      "ftp://127.0.0.1\n/", "ftp://alice:pw%0a@127.0.0.1/", "127.0.0.1\r\n", "ftp://127.0.0.1/%1f"
   };
   for(size_t i = 0; i < sizeof(bad_urls) / sizeof(bad_urls[0]); i++) {
      ApiStatus st = open_url(svc, bad_urls[i], 0);
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   {
      ApiSessionOpenParams p;
      p.url_or_host.set("ftp://127.0.0.1/");
      p.user.set("al\nice");
      p.password.set("pw");
      p.has_password = true;
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      p.user.set("alice");
      p.password.set("p\r\nw");
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      // user, password and slot name are literal text: "%0d" is not a CR, so it is accepted
      p.password.set("p%0d%0aw");
      assert(svc.OpenSession(p, 0).ok());
      p.password.set("pw");
      p.user.set("a%00b");
      assert(svc.OpenSession(p, 0).ok());
      p.user.set("alice");
      p.proto.set("ftp\r\n");
      assert(svc.OpenSession(p, 0).code != LFTP_API_OK);
      p.proto.set(0);
      p.slot_name.set("sl\not");
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   }

   // credentials: ~/.netrc and other sessions' passwords are never consulted
   {
      Sandbox home;
      write_file(home.sub(".netrc"), "machine 127.0.0.1 login alice password netrcpass\n");
      assert(chmod(home.sub(".netrc"), 0600) == 0);
      char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : 0;
      assert(setenv("HOME", home.root.get(), 1) == 0);

      ApiSessionInfo first;
      assert(open_url(svc, "ftp://alice:topsecret@127.0.0.1:2121/pub", &first).ok());
      ApiStatus st = open_user(svc, "ftp://127.0.0.1:2121", "alice", 0, 0);
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(open_url(svc, "ftp://alice@127.0.0.1:2121", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(open_url(svc, "ftp://alice@127.0.0.1:2121/pub", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(open_user(svc, "ftp://127.0.0.1:2121", "alice", 0, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

      ApiSessionInfo blank;
      assert(open_user(svc, "ftp://127.0.0.1:2121", "alice", "", &blank).ok());   // explicit blank password
      assert(!blank.has_password);
      FileAccess *fa = 0;
      assert(svc.BorrowSessionFileAccess(blank.session_id, &fa).ok());
      assert(fa->GetPassword() == 0 || fa->GetPassword()[0] == 0);
      assert(fa->GetUser() && !strcmp(fa->GetUser(), "alice"));
      assert(!strcmp(S(blank.connect_url), "ftp://alice@127.0.0.1:2121"));

      ApiSessionOpenParams p;
      p.url_or_host.set("ftp://127.0.0.1:2121");
      p.anonymous = true;
      ApiSessionInfo anon;
      assert(svc.OpenSession(p, &anon).ok());
      assert(!strcmp(S(anon.user), ""));
      assert(svc.BorrowSessionFileAccess(anon.session_id, &fa).ok());
      assert(fa->GetPassword() == 0 || fa->GetPassword()[0] == 0);
      p.user.set("alice");
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      p.user.set(0);
      p.has_password = true;
      p.password.set("");
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      p.anonymous = false;
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);   // password without user
      assert(open_url(svc, "ftp://:pw@127.0.0.1", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(open_url(svc, "ftp://alice:@127.0.0.1", &blank).ok());          // explicit empty password in the URL
      assert(!blank.has_password);

      // a user starting with '-' would become an ssh option
      assert(open_user(svc, "sftp://127.0.0.1", "-oProxyCommand=evil", "pw", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(open_user(svc, "fish://127.0.0.1", "-oProxyCommand=evil", "pw", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(open_url(svc, "sftp://%2DoProxyCommand%3Devil:pw@127.0.0.1", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

      assert(setenv("HOME", home.root.get(), 1) == 0);
      assert(svc.CloseSession(first.session_id, true).ok());
      if(old_home) {
         assert(setenv("HOME", old_home, 1) == 0);
         free(old_home);
      }
   }

   // redaction: nothing returned or reported contains the password
   assert(open_url(svc, "ftp://alice:topsecret@127.0.0.1:2121/pub", &info).ok());
   CHECK_EQ(S(info.user), "alice");
   assert(info.has_password);
   CHECK_EQ(S(info.remote_cwd), "~/pub");
   CHECK_EQ(S(info.connect_url), "ftp://alice:***@127.0.0.1:2121/pub");
   assert(!info_contains(info, "topsecret"));
   const char *pw_id = info.session_id.get();
   ApiSessionInfo again;
   assert(svc.GetSession(pw_id, &again).ok());
   assert(!info_contains(again, "topsecret"));
   assert(!strcmp(S(again.connect_url), "ftp://alice:***@127.0.0.1:2121/pub"));

   assert(open_url(svc, "ftp://alice:topsecret@127.0.0.1:2121/%2Fpub", &info).ok());
   CHECK_EQ(S(info.remote_cwd), "/pub");
   CHECK_EQ(S(info.connect_url), "ftp://alice:***@127.0.0.1:2121/%2Fpub");
   assert(!info_contains(info, "topsecret"));

   {
      xarray_p<ApiSessionInfo> &list = scratch_session_list();
      assert(svc.ListSessions(list).ok());
      assert(list.count() > 3);
      for(int i = 0; i < list.count(); i++)
         assert(!info_contains(*list[i], "topsecret"));
   }

   // a URL carrying the password inside a path never leaks through the cwd either
   assert(open_url(svc, "ftp://alice:topsecret@127.0.0.1/a/ftp://bob:hunter2@h/x", &info).ok());
   assert(!info_contains(info, "topsecret") && !info_contains(info, "hunter2"));

   // errors never echo what was typed
   const char *secrets[] = {
      "ftp://alice:topsecret@127.0.0.1:99999/\r\n", "gopher://alice:topsecret@127.0.0.1/", "ftp://alice:topsecret@ho st/",
      "file://alice:topsecret@localhost/etc", "ftp://alice:topsecret@127.0.0.1/a%00"
   };
   for(size_t i = 0; i < sizeof(secrets) / sizeof(secrets[0]); i++) {
      ApiStatus st = open_url(svc, secrets[i], 0);
      assert(st.code != LFTP_API_OK);
      assert(!status_contains(st, "topsecret") && !status_contains(st, "alice") && !status_contains(st, "127.0.0.1"));
   }

   // http: the cwd URL is rebuilt without userinfo
   assert(open_url(svc, "http://u:pw@127.0.0.1:8080/app/", &info).ok());
   assert(!strcmp(S(info.proto), "http"));
   CHECK_EQ(S(info.remote_cwd), "/app/");
   CHECK_EQ(S(info.connect_url), "http://u:***@127.0.0.1:8080/app/");
   FileAccess *hfa = 0;
   assert(svc.BorrowSessionFileAccess(info.session_id, &hfa).ok());
   assert(!hfa->GetCwd().is_file);
   assert(hfa->GetCwd().url && !strstr(hfa->GetCwd().url, "pw") && !strstr(hfa->GetCwd().url, "u:"));
   assert(open_url(svc, "http://127.0.0.1:8080/app/dir/file", &info).ok());
   CHECK_EQ(S(info.remote_cwd), "/app/dir/file");
   assert(svc.BorrowSessionFileAccess(info.session_id, &hfa).ok());
   assert(hfa->GetCwd().is_file);
   CHECK_EQ(S(info.connect_url), "http://127.0.0.1:8080/app/dir/file");
   assert(open_url(svc, "http://127.0.0.1:8080", &info).ok());
   CHECK_EQ(S(info.remote_cwd), "/");

   // bookmarks
   assert(bm.SetBookmark("mirror1", "ftp://alice:s3cr3t@127.0.0.1:2121/pub", true).ok());
   assert(open_url(svc, "mirror1", &info).ok());
   assert(!strcmp(S(info.proto), "ftp"));
   assert(!strcmp(S(info.host), "127.0.0.1"));
   CHECK_EQ(S(info.user), "alice");
   assert(info.has_password);
   CHECK_EQ(S(info.remote_cwd), "~/pub");
   assert(!info_contains(info, "s3cr3t"));
   {
      ApiSessionOpenParams p;
      p.url_or_host.set("mirror1");
      p.no_bookmark = true;   // "mirror1" is now a host name
      assert(svc.OpenSession(p, &info).ok());
      assert(!strcmp(S(info.host), "mirror1"));
      CHECK_EQ(S(info.user), "");
      p.no_bookmark = false;
      p.proto.set("ftp");     // an explicit protocol also means "host"
      assert(svc.OpenSession(p, &info).ok());
      assert(!strcmp(S(info.host), "mirror1"));
   }
   // a bookmark without a stored password needs one from the caller
   assert(bm.SetBookmark("nopw", "ftp://alice@127.0.0.1:2121/x").ok());
   assert(open_url(svc, "nopw", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   {
      ApiSessionOpenParams p;
      p.url_or_host.set("nopw");
      p.has_password = true;
      p.password.set("pw");
      assert(svc.OpenSession(p, &info).ok());
      assert(info.has_password && !strcmp(S(info.user), "alice"));
      CHECK_EQ(S(info.remote_cwd), "~/x");
   }
   // stored but rejected bookmarks are reported, never dialled as a host name
   lftp_bookmarks.Add("evil", "ftp://127.0.0.1/dir; !id");
   lftp_bookmarks.Add("loop", "bm:loop");
   lftp_bookmarks.Add("gopherbm", "gopher://127.0.0.1/");
   lftp_bookmarks.Add("outside", "file:///etc");
   int sessions_before = session_count(svc);
   assert(open_url(svc, "evil", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "loop", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "gopherbm", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(open_url(svc, "outside", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(session_count(svc) == sessions_before);
   assert(bm.DeleteBookmark("mirror1").ok());
   assert(bm.DeleteBookmark("nopw").ok());
   lftp_bookmarks.Remove("evil");
   lftp_bookmarks.Remove("loop");
   lftp_bookmarks.Remove("gopherbm");
   lftp_bookmarks.Remove("outside");

   // slot binding is exercised in test_slots_and_scache_lifecycle; here only the name syntax
   {
      ApiSessionOpenParams p;
      p.url_or_host.set("ftp://127.0.0.1");
      p.slot_name.set("pr od");
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   }

   // ids: stale and NULL handling, never reused, NULL out accepted
   ApiSessionInfo a, b;
   assert(open_url(svc, "ftp://127.0.0.1:2121", &a).ok());
   const char *a_id = a.session_id.get();
   xstring a_copy(a_id);
   assert(svc.CloseSession(a_copy, true).ok());
   assert(svc.CloseSession(a_copy, true).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.GetSession(a_copy, &a).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.GetSession(a_copy, 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.CloseSession(0, true).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.GetSession(0, &a).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.BorrowSessionFileAccess(a_copy, &hfa).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.BorrowSessionFileAccess(0, &hfa).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.BorrowSessionFileAccess(pw_id, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   xstring_c lcwd;
   assert(svc.GetSessionLocalCwd(a_copy, &lcwd).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.GetSessionLocalCwd(pw_id, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "ftp://127.0.0.1:2121", &b).ok());
   assert(strcmp(S(b.session_id), a_copy.get()) != 0);
   assert(open_url(svc, "ftp://127.0.0.1:2121", 0).ok());   // out may be NULL

   // CloseSession(disconnect=false) recycles a connectable session into the pool
   int pooled_before = 0;
   for(int n = 0; n < SessionPool::PoolCapacity(); n++)
      if(SessionPool::PeekSession(n))
         pooled_before++;
   assert(svc.CloseSession(b.session_id, false).ok());
   int pooled_after = 0;
   for(int n = 0; n < SessionPool::PoolCapacity(); n++)
      if(SessionPool::PeekSession(n))
         pooled_after++;
   assert(pooled_after == pooled_before + 1);
   SessionPool::CloseAllNonBlocking();
}

// ---------------------------------------------------------------------------
// Synchronous login and cd behaviour (no network is touched)
// ---------------------------------------------------------------------------

static ApiStatus login_user(SessionSlotService &svc, const char *id, const char *user, const char *pass,
                            bool verify = false, ApiSessionInfo *out = 0)
{
   return svc.LoginSession(id, user, pass, verify, out);
}

static void test_literal_credentials_and_login_arguments()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   assert(ResMgr::Set("bmk:auto-sync", 0, "no") == 0);

   // user and password are literal text: a "%0a" inside them is not a newline and
   // must reach the server unchanged; only raw control characters are refused.
   ApiSessionOpenParams p;
   p.url_or_host.set("ftp://127.0.0.1:2121/pub");
   p.user.set("al%0aice");
   p.password.set("p%0d%0aw%00");
   p.has_password = true;
   ApiSessionInfo info;
   assert(svc.OpenSession(p, &info).ok());
   CHECK_EQ(S(info.user), "al%0aice");
   assert(info.has_password);
   FileAccess *fa = 0;
   assert(svc.BorrowSessionFileAccess(info.session_id, &fa).ok());
   assert(!strcmp(fa->GetUser(), "al%0aice"));
   assert(!strcmp(fa->GetPassword(), "p%0d%0aw%00"));
   assert(!info_contains(info, "p%0d%0aw"));
   xstring id1(info.session_id.get());

   p.password.set("p\nw");
   assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   p.password.set("pw");
   p.user.set("al\rice");
   assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   // parts decoded from a URL keep both checks
   assert(open_url(svc, "ftp://al%0aice:pw@127.0.0.1/", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_url(svc, "ftp://alice:p%0aw@127.0.0.1/", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

   // LoginSession: same literal rules
   assert(login_user(svc, id1, "bo%0ab", "pw%0d", false, &info).ok());
   CHECK_EQ(S(info.user), "bo%0ab");
   assert(svc.BorrowSessionFileAccess(id1, &fa).ok());
   assert(!strcmp(fa->GetPassword(), "pw%0d"));
   assert(login_user(svc, id1, "bo\nb", "pw", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(login_user(svc, id1, "bob", "p\r", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.GetSession(id1, &info).ok());
   CHECK_EQ(S(info.user), "bo%0ab");   // a refused login changes nothing

   // user without password (~/.netrc oracle), empty user, NULL id
   assert(login_user(svc, id1, "bob", 0, false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(login_user(svc, id1, "", "pw", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(login_user(svc, id1, 0, "pw", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(login_user(svc, 0, "bob", "pw", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(login_user(svc, "s999", "bob", "pw", false, 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.AnonymousLoginSession("s999", false, 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.AnonymousLoginSession(0, false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

   // explicit blank password is fine; login resets the cwd to the home directory
   assert(svc.ChangeRemoteDir(id1, "deeper", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "~/deeper");
   assert(login_user(svc, id1, "alice", "", false, &info).ok());
   CHECK_EQ(S(info.user), "alice");
   assert(!info.has_password);
   CHECK_EQ(S(info.remote_cwd), "~");
   assert(info.state == LFTP_API_SESSION_READY);
   assert(svc.AnonymousLoginSession(id1, false, &info).ok());
   CHECK_EQ(S(info.user), "");
   assert(!info.has_password);
   assert(svc.BorrowSessionFileAccess(id1, &fa).ok());
   assert(fa->GetUser() == 0 && fa->GetPassword() == 0);
   assert(login_user(svc, id1, "alice", "pw", false, &info).ok());
   assert(info.has_password);
   CHECK_EQ(S(info.connect_url), "ftp://alice:***@127.0.0.1:2121");

   // a user starting with '-' would become an ssh option
   ApiSessionInfo sf;
   if(open_url(svc, "sftp://127.0.0.1:2222", &sf).ok()) {
      assert(login_user(svc, sf.session_id, "-oProxyCommand=x", "pw", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(login_user(svc, sf.session_id, "bob", "pw", false, 0).ok());
   }

   // cd without verification composes against the current cwd
   ApiSessionInfo ci;
   assert(open_url(svc, "ftp://127.0.0.1:2121/pub", &ci).ok());
   xstring cid(ci.session_id.get());
   assert(svc.ChangeRemoteDir(cid, "releases", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "~/pub/releases");
   assert(svc.ChangeRemoteDir(cid, "x/../y", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "~/pub/releases/y");
   assert(svc.ChangeRemoteDir(cid, "..", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "~/pub/releases");
   assert(svc.ChangeRemoteDir(cid, "/srv/ftp", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "/srv/ftp");
   assert(svc.ChangeRemoteDir(cid, "~", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "~");
   assert(info.state == LFTP_API_SESSION_READY && info.last_error_code == LFTP_API_OK);

   // refusals leave the cwd alone and do not fill the output
   ApiSessionInfo untouched;
   assert(svc.ChangeRemoteDir(cid, "", false, &untouched).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(untouched.session_id.get() == 0);
   assert(svc.ChangeRemoteDir(cid, 0, false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ChangeRemoteDir(cid, "ftp://other.example/x", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ChangeRemoteDir(cid, "http://other.example/", true, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ChangeRemoteDir(cid, "a\r\nDELE x", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ChangeRemoteDir(cid, "a%0d%0aDELE%20x", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ChangeRemoteDir(cid, "a%00b", true, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ChangeRemoteDir(0, "x", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ChangeRemoteDir("s999", "x", false, 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.GetSession(cid, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "~");

   // trailing-slash protocols: cd names a directory, so successive relative cds compose
   ApiSessionInfo hi;
   assert(open_url(svc, "http://127.0.0.1:8080/app/", &hi).ok());
   xstring hid(hi.session_id.get());
   assert(svc.ChangeRemoteDir(hid, "dir", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "/app/dir");
   assert(svc.ChangeRemoteDir(hid, "sub", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "/app/dir/sub");
   assert(svc.BorrowSessionFileAccess(hid, &fa).ok());
   assert(!fa->GetCwd().is_file);
   assert(fa->GetCwd().url && !strcmp(fa->GetCwd().url, "http://127.0.0.1:8080/app/dir/sub/"));
   // "/~user" makes Path::Change drop the URL form; the cwd must stay a URL
   assert(svc.ChangeRemoteDir(hid, "/~user", false, &info).ok());
   assert(svc.BorrowSessionFileAccess(hid, &fa).ok());
   assert(fa->GetCwd().url);
   CHECK_EQ(fa->GetCwd().url, "http://127.0.0.1:8080/~user/");
   assert(svc.GetSession(hid, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "/~user");
   assert(svc.ChangeRemoteDir(hid, "sub", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "/~user/sub");
   assert(svc.BorrowSessionFileAccess(hid, &fa).ok());
   assert(fa->GetCwd().url);
   CHECK_EQ(fa->GetCwd().url, "http://127.0.0.1:8080/~user/sub/");
   // "/~" is a directory like any other, and "~" alone is the root
   assert(svc.ChangeRemoteDir(hid, "/~", false, &info).ok());
   assert(svc.BorrowSessionFileAccess(hid, &fa).ok());
   assert(fa->GetCwd().url);
   CHECK_EQ(fa->GetCwd().url, "http://127.0.0.1:8080/~/");
   assert(svc.ChangeRemoteDir(hid, "~/app", false, &info).ok());
   assert(svc.BorrowSessionFileAccess(hid, &fa).ok());
   CHECK_EQ(fa->GetCwd().url, "http://127.0.0.1:8080/app/");
   assert(svc.ChangeRemoteDir(hid, "~", false, &info).ok());
   assert(svc.BorrowSessionFileAccess(hid, &fa).ok());
   CHECK_EQ(fa->GetCwd().url, "http://127.0.0.1:8080/");
   assert(open_url(svc, "http://127.0.0.1:8080/~/", &hi).ok());
   CHECK_EQ(S(hi.remote_cwd), "/~/");

   // DisconnectIdleSession on idle sessions that have nothing to disconnect
   assert(svc.DisconnectIdleSession(cid, false).ok());
   assert(svc.DisconnectIdleSession(0, true).ok());
   assert(svc.DisconnectIdleSession(0, false).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.DisconnectIdleSession("s999", false).code == LFTP_API_ERR_NOT_FOUND);
}

static void test_file_session_cd_and_login()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   char *cwd_before = getcwd(0, 0);
   assert(cwd_before != 0);

   ApiSessionInfo fi;
   assert(open_url(svc, "file://", &fi).ok());
   xstring fid(fi.session_id.get());
   ApiSessionInfo info;
   assert(svc.ChangeRemoteDir(fid, "dir_a/sub", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), sb.sub("dir_a/sub"));
   assert(info.state == LFTP_API_SESSION_READY);
   expect_cwd_unchanged(cwd_before);
   // verify=true never starts an async operation on file: (LocalAccess would chdir())
   assert(svc.ChangeRemoteDir(fid, sb.sub("dir_a"), true, &info).ok());
   CHECK_EQ(S(info.remote_cwd), sb.sub("dir_a"));
   assert(info.state == LFTP_API_SESSION_READY);
   // ".." is refused even where it would stay inside the sandbox
   assert(svc.ChangeRemoteDir(fid, "..", true, 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.ChangeRemoteDir(fid, "sub/..", false, 0).code == LFTP_API_ERR_POLICY_DENIED);
   FileAccess *fa = 0;
   assert(svc.BorrowSessionFileAccess(fid, &fa).ok());
   assert(!fa->IsOpen());
   assert(svc.ChangeRemoteDir(fid, sb.sub("dir_b"), true, &info).ok());
   CHECK_EQ(S(info.remote_cwd), sb.sub("dir_b"));
   assert(svc.ChangeRemoteDir(fid, sb.root.get(), false, &info).ok());

   // escapes: "..", "~", absolute outside, a symlink out
   assert(svc.ChangeRemoteDir(fid, "..", false, &info).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.ChangeRemoteDir(fid, "/etc", false, 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.ChangeRemoteDir(fid, "dir_a/../..", false, 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(symlink("/etc", sb.sub("escape")) == 0);
   assert(svc.ChangeRemoteDir(fid, "escape", false, 0).code == LFTP_API_ERR_POLICY_DENIED);
   char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : 0;
   assert(setenv("HOME", "/etc", 1) == 0);
   assert(svc.ChangeRemoteDir(fid, "~", false, 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.ChangeRemoteDir(fid, "~/ssl", true, 0).code == LFTP_API_ERR_POLICY_DENIED);
   if(old_home) {
      assert(setenv("HOME", old_home, 1) == 0);
      free(old_home);
   }
   assert(svc.ChangeRemoteDir(fid, "missing", false, 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.ChangeRemoteDir(fid, "plain.txt", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ChangeRemoteDir(fid, "file:///etc", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ChangeRemoteDir(fid, "", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.GetSession(fid, &info).ok());
   CHECK_EQ(S(info.remote_cwd), sb.root.get());   // every refusal left the cwd alone

   // Login and Connect reset the cwd to "~", which would escape confinement
   assert(login_user(svc, fid, "alice", "pw", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(login_user(svc, fid, "alice", "pw", true, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.AnonymousLoginSession(fid, false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.AnonymousLoginSession(fid, true, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.GetSession(fid, &info).ok());
   CHECK_EQ(S(info.remote_cwd), sb.root.get());
   assert(svc.BorrowSessionFileAccess(fid, &fa).ok());
   assert(!strcmp(fa->GetCwd().path.get(), sb.root.get()));

   assert(svc.DisconnectIdleSession(fid, false).ok());   // nothing to disconnect, not an error
   assert(svc.CloseSession(fid, false).ok());
   expect_cwd_unchanged(cwd_before);
   free(cwd_before);
}

static const int PUMP_LIMIT = 20000;   // x 300us: a hard 6s+ bound per wait

static void pump_once(MockFtpServer &srv, SessionSlotService &svc)
{
   srv.Step();
   SMTask::Schedule();
   svc.TickVerifications();
   srv.Step();
   usleep(300);
}

static void pump_n(MockFtpServer &srv, SessionSlotService &svc, int n)
{
   for(int i = 0; i < n; i++)
      pump_once(srv, svc);
}

static void fail_wait(const char *what)
{
   (void)fprintf(stderr, "api-sessions: timed out waiting for %s\n", what);
   abort();
}

static void wait_state(MockFtpServer &srv, SessionSlotService &svc, const char *id,
                       lftp_api_session_state_t want, ApiSessionInfo *out)
{
   xstring sid(id);
   for(int i = 0; i < PUMP_LIMIT; i++) {
      pump_once(srv, svc);
      ApiSessionInfo cur;
      assert(svc.GetSession(sid, &cur).ok());
      if(cur.state == want) {
         if(out)
            assert(svc.GetSession(sid, out).ok());
         return;
      }
      // a verification may only move to READY or ERROR, never back
      if(cur.state != LFTP_API_SESSION_VERIFYING) {
         (void)fprintf(stderr, "api-sessions: session %s is in state %d (wanted %d), error %d \"%s\"\nserver log:\n%s\n",
                 S(cur.session_id), static_cast<int>(cur.state), static_cast<int>(want),
                 static_cast<int>(cur.last_error_code), S(cur.last_error), srv.log.get() ? srv.log.get() : "");
         abort();
      }
   }
   fail_wait("session state");
}

static void wait_disconnected(MockFtpServer &srv, SessionSlotService &svc, const char *id)
{
   xstring sid(id);
   for(int i = 0; i < PUMP_LIMIT; i++) {
      pump_once(srv, svc);
      ApiSessionInfo cur;
      assert(svc.GetSession(sid, &cur).ok());
      if(!cur.is_connected)
         return;
   }
   fail_wait("session to disconnect");
}

static void wait_clients(MockFtpServer &srv, SessionSlotService &svc, int open_clients)
{
   for(int i = 0; i < PUMP_LIMIT; i++) {
      pump_once(srv, svc);
      if(srv.OpenClients() == open_clients)
         return;
   }
   fail_wait("server connection count");
}

static void open_verified(SessionSlotService &svc, const char *url, ApiSessionInfo *out)
{
   ApiSessionOpenParams p;
   p.url_or_host.set(url);
   p.verify = true;
   assert(svc.OpenSession(p, out).ok());
}

static int pooled_ftp_count(bool connected_only)
{
   int n = 0;
   for(int i = 0; i < SessionPool::PoolCapacity(); i++) {
      const FileAccess *f = SessionPool::PeekSession(i);
      if(f && !strcmp(f->GetProto(), "ftp") && (!connected_only || f->IsConnected()))
         n++;
   }
   return n;
}

static void test_loopback_mock_ftp_live_verification()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);

   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:timeout", 0, "20");
   (void)ResMgr::Set("ftp:ssl-allow", 0, "no");
   (void)ResMgr::Set("ftp:use-feat", 0, "no");

   MockFtpServer srv;
   xstring base;
   base.setf("127.0.0.1:%d", srv.Port());
   xstring url;

   // Case 1: valid login and initial path
   url.setf("ftp://alice:goodpass@%s/pub", base.get());
   ApiSessionInfo info;
   open_verified(svc, url, &info);
   xstring s1(info.session_id.get());
   assert(info.state == LFTP_API_SESSION_VERIFYING);
   CHECK_EQ(S(info.remote_cwd), "~/pub");
   FileAccess *fa = 0;
   assert(svc.BorrowSessionFileAccess(s1, &fa).code == LFTP_API_ERR_CONFLICT);
   // everything that would disturb the running verification is refused
   assert(svc.ChangeRemoteDir(s1, "x", false, 0).code == LFTP_API_ERR_CONFLICT);
   assert(svc.ChangeRemoteDir(s1, "x", true, 0).code == LFTP_API_ERR_CONFLICT);
   assert(login_user(svc, s1, "bob", "bobpass", false, 0).code == LFTP_API_ERR_CONFLICT);
   assert(svc.AnonymousLoginSession(s1, false, 0).code == LFTP_API_ERR_CONFLICT);
   assert(svc.DisconnectIdleSession(s1, false).code == LFTP_API_ERR_CONFLICT);
   assert(svc.DisconnectIdleSession(0, true).ok());   // all_sessions skips it
   assert(svc.GetSession(s1, &info).ok() && info.state == LFTP_API_SESSION_VERIFYING);
   wait_state(srv, svc, s1, LFTP_API_SESSION_READY, &info);
   assert(info.is_connected);
   CHECK_EQ(S(info.remote_cwd), "/home/alice/pub");
   assert(info.last_error_code == LFTP_API_OK && !strcmp(S(info.last_error), ""));
   assert(!info_contains(info, "goodpass"));
   assert(srv.Saw("USER alice") && srv.Saw("PASS goodpass") && srv.Saw("PWD") && srv.Saw("CWD pub"));
   assert(svc.BorrowSessionFileAccess(s1, &fa).ok());
   assert(!fa->IsOpen());
   assert(!strcmp(fa->GetCwd().path.get(), "/home/alice/pub"));

   // Case 2: verified cd, success then failure with rollback
   assert(svc.ChangeRemoteDir(s1, "releases", true, &info).ok());
   assert(info.state == LFTP_API_SESSION_VERIFYING);
   CHECK_EQ(S(info.remote_cwd), "/home/alice/pub");   // not final before the server agrees
   wait_state(srv, svc, s1, LFTP_API_SESSION_READY, &info);
   CHECK_EQ(S(info.remote_cwd), "/home/alice/pub/releases");
   assert(srv.Saw("CWD releases"));

   assert(svc.ChangeRemoteDir(s1, "missing", true, &info).ok());
   wait_state(srv, svc, s1, LFTP_API_SESSION_ERROR, &info);
   assert(info.last_error_code == LFTP_API_ERR_NOT_FOUND);
   assert(strstr(S(info.last_error), "550") != 0);
   CHECK_EQ(S(info.remote_cwd), "/home/alice/pub/releases");   // rolled back
   assert(svc.BorrowSessionFileAccess(s1, &fa).ok());
   assert(!fa->IsOpen());
   assert(!strcmp(fa->GetCwd().path.get(), "/home/alice/pub/releases"));
   // an ERROR session stays usable: the next verified cd starts again and clears the error
   assert(svc.ChangeRemoteDir(s1, "..", true, &info).ok());
   assert(info.state == LFTP_API_SESSION_VERIFYING);
   assert(info.last_error_code == LFTP_API_OK && !strcmp(S(info.last_error), ""));
   wait_state(srv, svc, s1, LFTP_API_SESSION_READY, &info);
   CHECK_EQ(S(info.remote_cwd), "/home/alice/pub");
   // an unverified cd on an ERROR session also clears it
   assert(svc.ChangeRemoteDir(s1, "missing", true, 0).ok());
   wait_state(srv, svc, s1, LFTP_API_SESSION_ERROR, 0);
   assert(svc.ChangeRemoteDir(s1, "releases", false, &info).ok());
   assert(info.state == LFTP_API_SESSION_READY && info.last_error_code == LFTP_API_OK);
   CHECK_EQ(S(info.remote_cwd), "/home/alice/pub/releases");
   assert(svc.ChangeRemoteDir(s1, "..", false, &info).ok());

   // an object a borrower left open is not touched
   assert(svc.BorrowSessionFileAccess(s1, &fa).ok());
   fa->Open("/home/alice/pub", FileAccess::CHANGE_DIR);
   assert(fa->IsOpen());
   assert(svc.ChangeRemoteDir(s1, "releases", false, 0).code == LFTP_API_ERR_CONFLICT);
   assert(login_user(svc, s1, "bob", "bobpass", false, 0).code == LFTP_API_ERR_CONFLICT);
   assert(svc.DisconnectIdleSession(s1, false).code == LFTP_API_ERR_CONFLICT);
   int quits_before = srv.quits;
   assert(svc.DisconnectIdleSession(0, true).ok());
   pump_n(srv, svc, 50);
   assert(srv.quits == quits_before);
   assert(svc.GetSession(s1, &info).ok() && info.is_connected);
   fa->Close();
   assert(!fa->IsOpen());

   // Case 4: DisconnectIdleSession
   assert(svc.DisconnectIdleSession(s1, false).ok());
   wait_disconnected(srv, svc, s1);
   assert(srv.Saw("QUIT"));
   wait_clients(srv, svc, 0);
   assert(svc.GetSession(s1, &info).ok());
   assert(!info.is_connected && info.state == LFTP_API_SESSION_READY);
   // the next verified operation reconnects on its own
   assert(svc.ChangeRemoteDir(s1, "releases", true, 0).ok());
   wait_state(srv, svc, s1, LFTP_API_SESSION_READY, &info);
   assert(info.is_connected);
   CHECK_EQ(S(info.remote_cwd), "/home/alice/pub/releases");
   assert(srv.accepted == 2);
   assert(svc.DisconnectIdleSession(0, true).ok());   // all_sessions
   wait_disconnected(srv, svc, s1);
   wait_clients(srv, svc, 0);

   // Case 3: failed login (530) with credential redaction
   url.setf("ftp://alice:badpass@%s/", base.get());
   ApiSessionInfo bad;
   open_verified(svc, url, &bad);
   xstring s2(bad.session_id.get());
   assert(bad.state == LFTP_API_SESSION_VERIFYING);
   wait_state(srv, svc, s2, LFTP_API_SESSION_ERROR, &bad);
   assert(bad.last_error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
   assert(strstr(S(bad.last_error), "***") != 0);
   assert(!info_contains(bad, "badpass"));
   assert(strstr(S(bad.last_error), "Login incorrect") != 0);

   // LoginSession on the ERROR session: new credentials, verified
   assert(login_user(svc, s2, "bob", "bobpass", true, &info).ok());
   assert(info.state == LFTP_API_SESSION_VERIFYING);
   assert(info.last_error_code == LFTP_API_OK && !strcmp(S(info.last_error), ""));
   CHECK_EQ(S(info.user), "bob");
   wait_state(srv, svc, s2, LFTP_API_SESSION_READY, &info);
   assert(info.is_connected);
   CHECK_EQ(S(info.remote_cwd), "/home/bob");   // login resets the cwd to the home directory
   assert(srv.Saw("USER bob") && srv.Saw("PASS bobpass"));

   // a failed verified login rolls back to the previous credentials and cwd
   assert(svc.ChangeRemoteDir(s2, "/srv/ftp", false, 0).ok());
   assert(login_user(svc, s2, "alice", "wrongagain", true, &info).ok());
   wait_state(srv, svc, s2, LFTP_API_SESSION_ERROR, &info);
   assert(info.last_error_code == LFTP_API_ERR_REMOTE_PROTOCOL);
   assert(!info_contains(info, "wrongagain"));
   CHECK_EQ(S(info.user), "bob");
   CHECK_EQ(S(info.remote_cwd), "/srv/ftp");
   assert(svc.BorrowSessionFileAccess(s2, &fa).ok());
   assert(!strcmp(fa->GetUser(), "bob") && !strcmp(fa->GetPassword(), "bobpass"));
   // and the restored credentials still work
   assert(svc.ChangeRemoteDir(s2, "/home/bob", true, 0).ok());
   wait_state(srv, svc, s2, LFTP_API_SESSION_READY, &info);
   CHECK_EQ(S(info.remote_cwd), "/home/bob");

   // a password that the server echoes raw is replaced as well
   assert(login_user(svc, s2, "dave", "davepass", true, 0).ok());
   wait_state(srv, svc, s2, LFTP_API_SESSION_ERROR, &info);
   assert(!info_contains(info, "davepass"));
   assert(strstr(S(info.last_error), "***") != 0);
   {
      xarray_p<ApiSessionInfo> &list = scratch_session_list();
      assert(svc.ListSessions(list).ok());
      for(int i = 0; i < list.count(); i++) {
         assert(!info_contains(*list[i], "badpass") && !info_contains(*list[i], "davepass"));
         assert(!info_contains(*list[i], "wrongagain") && !info_contains(*list[i], "goodpass"));
      }
   }

   // a raw password with URL metacharacters, echoed by the server: no fragment may survive
   {
      static const char *const odd[] = { "p@q/r", "p@q r", "a/b@c:d e" };
      static const char *const frag[] = { "q/r", "q r", "c:d e" };
      for(size_t k = 0; k < sizeof(odd) / sizeof(odd[0]); k++) {
         static const char *const users[] = { "dave", "erin" };   // dave: raw echo, erin: echoed inside a URL
         for(size_t u = 0; u < 2; u++) {
            assert(login_user(svc, s2, users[u], odd[k], true, 0).ok());
            wait_state(srv, svc, s2, LFTP_API_SESSION_ERROR, &info);
            assert(strstr(S(info.last_error), "***") != 0);
            assert(!strstr(S(info.last_error), frag[k]));
            assert(!strstr(S(info.last_error), odd[k]));
            assert(!info_contains(info, frag[k]));
         }
      }
   }

   // a password that is also URL structure must not hide or expose another URL's password
   {
      static const char *const pws[] = { "ftp", "http", "@", "/", ":", "//", "x://y", "a b%c", "a:b@c/d e", "ftp:",
                                         " ftp", "see ftp", "(ftp", "=http", "see ftp:", "a ftp", "%20ftp" };
      // frank: raw echo, gina: percent-encoded echo, iris: URL after an encoded space
      static const char *const users[] = { "frank", "gina", "iris" };
      for(size_t k = 0; k < sizeof(pws) / sizeof(pws[0]); k++) {
         for(size_t u = 0; u < 3; u++) {
            assert(login_user(svc, s2, users[u], pws[k], true, 0).ok());
            wait_state(srv, svc, s2, LFTP_API_SESSION_ERROR, &info);
            assert(!info_contains(info, "hunter2"));
            assert(!info_contains(info, "hunter3"));
            assert(!info_contains(info, "hunter4"));
            assert(!info_contains(info, "hunter5"));
            assert(!strstr(S(info.last_error), "c:d e") && !strstr(S(info.last_error), "a%20b%25c"));
            assert(strstr(S(info.last_error), "***") != 0);
         }
      }
   }

   // a literal "%0a" password reaches the server unchanged
   assert(login_user(svc, s2, "carol", "p%0aw", true, &info).ok());
   wait_state(srv, svc, s2, LFTP_API_SESSION_READY, &info);
   assert(srv.Saw("PASS p%0aw\n"));
   CHECK_EQ(S(info.remote_cwd), "/home/carol");

   // anonymous login, verified
   assert(svc.AnonymousLoginSession(s2, true, &info).ok());
   assert(info.state == LFTP_API_SESSION_VERIFYING);
   wait_state(srv, svc, s2, LFTP_API_SESSION_READY, &info);
   CHECK_EQ(S(info.user), "");
   CHECK_EQ(S(info.remote_cwd), "/srv/ftp");
   assert(srv.Saw("USER anonymous"));

   // unverified login: no traffic, cwd reset to "~", ready at once. The home directory bob had
   // earlier is not known any more: it was only remembered by objects (cached listings) that held
   // bob's password after his session had gone on to another login, and those are gone.
   int accepted_before = srv.accepted;
   assert(login_user(svc, s2, "bob", "bobpass", false, &info).ok());
   assert(info.state == LFTP_API_SESSION_READY);
   CHECK_EQ(S(info.remote_cwd), "~");
   pump_n(srv, svc, 50);
   assert(srv.accepted == accepted_before);

   // CloseSession on a live connection, disconnect=true: the server sees QUIT or EOF
   assert(svc.DisconnectIdleSession(0, true).ok());
   wait_clients(srv, svc, 0);
   assert(svc.ChangeRemoteDir(s1, ".", true, 0).ok());
   wait_state(srv, svc, s1, LFTP_API_SESSION_READY, &info);
   assert(info.is_connected);
   int closed_before = srv.quits + srv.eofs;
   assert(svc.CloseSession(s1, true).ok());
   assert(svc.CloseSession(s1, true).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.GetSession(s1, &info).code == LFTP_API_ERR_NOT_FOUND);
   wait_clients(srv, svc, 0);
   assert(srv.quits + srv.eofs > closed_before);

   // CloseSession(disconnect=false) on a verified live connection lands in the pool, still connected
   url.setf("ftp://alice:goodpass@%s/pub", base.get());
   ApiSessionInfo pooled;
   open_verified(svc, url, &pooled);
   xstring s3(pooled.session_id.get());
   wait_state(srv, svc, s3, LFTP_API_SESSION_READY, &pooled);
   assert(pooled.is_connected);
   int pooled_before = pooled_ftp_count(true);
   assert(svc.CloseSession(s3, false).ok());
   assert(svc.GetSession(s3, &info).code == LFTP_API_ERR_NOT_FOUND);
   assert(pooled_ftp_count(true) == pooled_before + 1);
   pump_n(srv, svc, 20);
   assert(srv.OpenClients() == 1);   // the connection is still up
   SessionPool::CloseAllNonBlocking();
   wait_clients(srv, svc, 0);

   // closing in the middle of a verification aborts it cleanly and never pools the object
   srv.stall_pass = true;
   int stalled_before = srv.Count("PASS goodpass");
   open_verified(svc, url, &pooled);
   xstring s4(pooled.session_id.get());
   for(int i = 0; i < PUMP_LIMIT && srv.Count("PASS goodpass") == stalled_before; i++)
      pump_once(srv, svc);
   assert(srv.Count("PASS goodpass") == stalled_before + 1);
   assert(svc.GetSession(s4, &info).ok() && info.state == LFTP_API_SESSION_VERIFYING);
   int pooled_idle = pooled_ftp_count(false);
   assert(svc.CloseSession(s4, false).ok());
   assert(pooled_ftp_count(false) == pooled_idle);
   assert(svc.GetSession(s4, &info).code == LFTP_API_ERR_NOT_FOUND);
   wait_clients(srv, svc, 0);
   srv.stall_pass = false;

   // closing a session whose verification is still waiting for the greeting
   url.setf("ftp://bob:bobpass@%s/", base.get());
   open_verified(svc, url, &pooled);
   xstring s5(pooled.session_id.get());
   assert(svc.CloseSession(s5, true).ok());
   pump_n(srv, svc, 100);
   wait_clients(srv, svc, 0);

   // the service tears down with a live, half-verified session without leaking
   url.setf("ftp://alice:goodpass@%s/pub", base.get());
   open_verified(svc, url, &pooled);
   pump_n(srv, svc, 5);
}

// ---------------------------------------------------------------------------
// Slots and the connection cache (scache)
// ---------------------------------------------------------------------------

static xarray_p<ApiSlotEntry> &scratch_slot_list()
{
   static xarray_p<ApiSlotEntry> list;   // see scratch_session_list()
   list.truncate();
   return list;
}

static xarray_p<ApiCachedSessionEntry> &scratch_cache_list()
{
   static xarray_p<ApiCachedSessionEntry> list;
   list.truncate();
   return list;
}

static bool slot_contains(const ApiSlotEntry &e, const char *needle)
{
   return strstr(S(e.name), needle) || strstr(S(e.proto), needle) || strstr(S(e.host), needle)
       || strstr(S(e.port), needle) || strstr(S(e.user), needle) || strstr(S(e.connect_url), needle)
       || strstr(S(e.remote_cwd), needle);
}

static bool cached_contains(const ApiCachedSessionEntry &e, const char *needle)
{
   return strstr(S(e.proto), needle) || strstr(S(e.host), needle) || strstr(S(e.port), needle)
       || strstr(S(e.user), needle) || strstr(S(e.connect_url), needle) || strstr(S(e.remote_cwd), needle);
}

static int slot_count(const SessionSlotService &svc)
{
   xarray_p<ApiSlotEntry> &list = scratch_slot_list();
   assert(svc.ListSlots(list).ok());
   return list.count();
}

static int cached_count(const SessionSlotService &svc)
{
   xarray_p<ApiCachedSessionEntry> &list = scratch_cache_list();
   assert(svc.ListCachedSessions(list).ok());
   return list.count();
}

// What the lftp CLI does: it builds a FileAccess itself and puts it into the
// process-global slot table or the connection cache, bypassing every API policy.
static FileAccess *cli_access(const char *proto, const char *host, const char *user, const char *pass)
{
   FileAccess *fa = FileAccess::New(proto, host, 0);
   assert(fa != 0);
   if(user)
      fa->Login(user, pass ? pass : "");
   return fa;
}

static void cli_set_slot(const char *name, FileAccess *fa)
{
   ConnectionSlot::Set(name, fa);
   SMTask::Delete(fa);   // the slot keeps a clone
}

static int cli_pool(FileAccess *fa)
{
   SessionPool::Reuse(fa);
   for(int i = 0; i < SessionPool::PoolCapacity(); i++) {
      if(SessionPool::PeekSession(i) == fa)
         return i;
   }
   return -1;
}

static ApiStatus open_slot(SessionSlotService &svc, const char *url, const char *slot, ApiSessionInfo *out = 0)
{
   ApiSessionOpenParams p;
   p.url_or_host.set(url);
   p.slot_name.set(slot);
   return svc.OpenSession(p, out);
}

static void test_slots_and_scache_lifecycle()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   SessionPool::CloseAllNonBlocking();
   ConnectionSlot::Cleanup();

   // a session opened with a slot name is bound to it, and the slot is redacted
   ApiSessionInfo info;
   assert(open_slot(svc, "ftp://alice:topsecret@127.0.0.1:2121/pub", "prod", &info).ok());
   xstring s1(info.session_id.get());
   CHECK_EQ(S(info.slot_name), "prod");
   ApiSlotEntry slot;
   assert(svc.GetSlot("prod", &slot).ok());
   CHECK_EQ(S(slot.name), "prod");
   CHECK_EQ(S(slot.proto), "ftp");
   CHECK_EQ(S(slot.host), "127.0.0.1");
   CHECK_EQ(S(slot.port), "2121");
   CHECK_EQ(S(slot.user), "alice");
   assert(slot.has_password && !slot.is_connected);
   CHECK_EQ(S(slot.connect_url), "ftp://alice:***@127.0.0.1:2121/pub");
   CHECK_EQ(S(slot.remote_cwd), "~/pub");
   assert(!slot_contains(slot, "topsecret"));
   {
      xarray_p<ApiSlotEntry> &list = scratch_slot_list();
      assert(svc.ListSlots(list).ok());
      assert(list.count() == 1);
      CHECK_EQ(S(list[0]->name), "prod");
      assert(!slot_contains(*list[0], "topsecret"));
      CHECK_EQ(S(list[0]->connect_url), "ftp://alice:***@127.0.0.1:2121/pub");
   }

   // a bound session pushes its cwd to the slot (unverified cd)
   assert(svc.ChangeRemoteDir(s1, "releases", false, &info).ok());
   CHECK_EQ(S(info.slot_name), "prod");
   assert(svc.GetSlot("prod", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "~/pub/releases");
   assert(!slot_contains(slot, "topsecret"));

   // OpenSessionFromSlot: a new, unbound, independent session with the slot's credentials
   ApiSessionInfo clone;
   assert(svc.OpenSessionFromSlot("prod", &clone).ok());
   xstring s2(clone.session_id.get());
   assert(strcmp(s2.get(), s1.get()) != 0);
   CHECK_EQ(S(clone.slot_name), "");
   CHECK_EQ(S(clone.user), "alice");
   assert(clone.has_password);
   CHECK_EQ(S(clone.remote_cwd), "~/pub/releases");
   assert(!info_contains(clone, "topsecret"));
   {
      FileAccess *fa = 0;
      assert(svc.BorrowSessionFileAccess(s2, &fa).ok());
      assert(!strcmp(fa->GetPassword(), "topsecret"));
   }
   assert(svc.ChangeRemoteDir(s2, "elsewhere", false, &clone).ok());
   assert(svc.GetSlot("prod", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "~/pub/releases");   // the clone is independent
   assert(svc.ChangeRemoteDir(s1, "..", false, 0).ok());
   assert(svc.GetSession(s2, &clone).ok());
   CHECK_EQ(S(clone.remote_cwd), "~/pub/releases/elsewhere");

   // SetSlotUrl: the open pipeline, so policy and redaction apply
   assert(svc.SetSlotUrl("stage", "http://u:pw@127.0.0.1:8080/app/", &slot).ok());
   CHECK_EQ(S(slot.proto), "http");
   CHECK_EQ(S(slot.port), "8080");
   CHECK_EQ(S(slot.user), "u");
   assert(slot.has_password);
   CHECK_EQ(S(slot.connect_url), "http://u:***@127.0.0.1:8080/app/");
   CHECK_EQ(S(slot.remote_cwd), "/app/");
   assert(!slot_contains(slot, "pw"));
   assert(svc.GetSlot("stage", &slot).ok());
   assert(!slot_contains(slot, "pw"));
   assert(slot_count(svc) == 2);
   // same site by SameSiteAs, different visual protocol: the slot must follow
   assert(svc.SetSlotUrl("stage", "https://u:pw@127.0.0.1:8080/app/", &slot).ok());
   CHECK_EQ(S(slot.proto), "https");
   assert(svc.GetSlot("stage", &slot).ok());
   CHECK_EQ(S(slot.proto), "https");
   assert(svc.SetSlotUrl("bad1", "gopher://127.0.0.1/", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetSlotUrl("bad2", "file:///etc", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetSlotUrl("bad3", "slot:prod", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetSlotUrl("bad4", "bm://x", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetSlotUrl("bad5", "ftp://-oProxyCommand=x/", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetSlotUrl("bad6", "ftp://alice@127.0.0.1/", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetSlotUrl("bad7", "ftp://127.0.0.1/%0d%0aDELE%20x", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetSlotUrl("bad8", "", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetSlotUrl("bad9", 0, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetSlotUrl("prod", "gopher://127.0.0.1/", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(slot_count(svc) == 2);   // nothing was created, the refused rewrite left "prod" alone
   assert(svc.GetSlot("prod", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "~/pub");   // s1's cd ".." moved it; the refused rewrite did not
   {
      static const char *const names[] = { "bad1", "bad2", "bad3", "bad4", "bad5", "bad6", "bad7", "bad8", "bad9" };
      for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
         assert(svc.GetSlot(names[i], 0).code == LFTP_API_ERR_NOT_FOUND);
   }

   // file: slots stay confined
   xstring file_url;
   file_url.setf("file://%s", sb.sub("dir_a"));
   assert(svc.SetSlotUrl("local", file_url, &slot).ok());
   CHECK_EQ(S(slot.proto), "file");
   CHECK_EQ(S(slot.remote_cwd), sb.sub("dir_a"));
   ApiSessionInfo local;
   assert(svc.OpenSessionFromSlot("local", &local).ok());
   xstring s3(local.session_id.get());
   CHECK_EQ(S(local.remote_cwd), sb.sub("dir_a"));
   assert(svc.ChangeRemoteDir(s3, "sub", false, &local).ok());
   assert(svc.ChangeRemoteDir(s3, "/etc", false, 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.GetSlot("local", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), sb.sub("dir_a"));   // unbound clone: the slot did not move

   // slot names: [A-Za-z0-9._-]{1,64}
   {
      xstring ok_name;
      for(int i = 0; i < 64; i++)
         ok_name.append('a');
      xstring long_name(ok_name.get());
      long_name.append('a');
      assert(svc.SetSlotUrl(ok_name, "ftp://127.0.0.1/", 0).ok());
      assert(svc.GetSlot(ok_name, 0).ok());
      assert(svc.DeleteSlot(ok_name).ok());
      const char *const bad_names[] = { "", "a b", "a/b", "a:b", "bad\n", "tab\t", "a%41", "n\xc3\xa4me", "../x" };
      for(size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++) {
         assert(svc.GetSlot(bad_names[i], 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
         assert(svc.SetSlotUrl(bad_names[i], "ftp://127.0.0.1/", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
         assert(svc.AssignSlotFromSession(bad_names[i], s1, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
         assert(svc.OpenSessionFromSlot(bad_names[i], 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
         assert(svc.DeleteSlot(bad_names[i]).code == LFTP_API_ERR_INVALID_ARGUMENT);
         if(bad_names[i][0])   // an empty slot name just means "no slot" when opening
            assert(open_slot(svc, "ftp://127.0.0.1/", bad_names[i], 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      }
      assert(svc.GetSlot(0, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(svc.GetSlot(long_name, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(svc.GetSlot("missing", 0).code == LFTP_API_ERR_NOT_FOUND);
      assert(svc.OpenSessionFromSlot("missing", 0).code == LFTP_API_ERR_NOT_FOUND);
      assert(svc.DeleteSlot("missing").code == LFTP_API_ERR_NOT_FOUND);
      assert(svc.AssignSlotFromSession("fresh", "nosuch", 0).code == LFTP_API_ERR_NOT_FOUND);
      assert(svc.AssignSlotFromSession("fresh", 0, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(slot_count(svc) == 3);
   }
   const int sessions_before = session_count(svc);
   assert(open_slot(svc, "ftp://127.0.0.1/", "bad name", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(open_slot(svc, "gopher://127.0.0.1/", "fresh", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(session_count(svc) == sessions_before);
   assert(svc.GetSlot("fresh", 0).code == LFTP_API_ERR_NOT_FOUND);

   // a session is bound to one slot and a slot to one session
   assert(svc.AssignSlotFromSession("prod", s2, &slot).ok());
   assert(svc.GetSession(s1, &info).ok());
   CHECK_EQ(S(info.slot_name), "");   // the earlier holder was unbound
   assert(svc.GetSession(s2, &clone).ok());
   CHECK_EQ(S(clone.slot_name), "prod");
   CHECK_EQ(S(slot.remote_cwd), "~/pub/releases/elsewhere");
   assert(svc.ChangeRemoteDir(s1, "ignored", false, 0).ok());
   assert(svc.GetSlot("prod", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "~/pub/releases/elsewhere");   // s1 no longer drives the slot
   assert(svc.ChangeRemoteDir(s2, "more", false, 0).ok());
   assert(svc.GetSlot("prod", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "~/pub/releases/elsewhere/more");

   assert(svc.AssignSlotFromSession("second", s2, &slot).ok());   // moving the session keeps the old slot
   assert(svc.GetSession(s2, &clone).ok());
   CHECK_EQ(S(clone.slot_name), "second");
   assert(svc.ChangeRemoteDir(s2, "last", false, 0).ok());
   assert(svc.GetSlot("second", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "~/pub/releases/elsewhere/more/last");
   assert(svc.GetSlot("prod", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "~/pub/releases/elsewhere/more");

   // SetSlotUrl unbinds the session that drove the slot
   assert(svc.SetSlotUrl("second", "ftp://127.0.0.1:2222/", 0).ok());
   assert(svc.GetSession(s2, &clone).ok());
   CHECK_EQ(S(clone.slot_name), "");
   assert(svc.ChangeRemoteDir(s2, "again", false, 0).ok());
   assert(svc.GetSlot("second", &slot).ok());
   CHECK_EQ(S(slot.port), "2222");
   CHECK_EQ(S(slot.remote_cwd), "~/");

   // DeleteSlot unbinds, and the next cd does not re-create the slot
   assert(svc.AssignSlotFromSession("temp", s2, 0).ok());
   assert(svc.DeleteSlot("temp").ok());
   assert(svc.GetSlot("temp", 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.GetSession(s2, &clone).ok());
   CHECK_EQ(S(clone.slot_name), "");
   assert(svc.ChangeRemoteDir(s2, "x", false, 0).ok());
   assert(svc.GetSlot("temp", 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.DeleteSlot("temp").code == LFTP_API_ERR_NOT_FOUND);

   // a slot removed or rewritten behind the service's back: no crash, no resurrection
   assert(svc.AssignSlotFromSession("shared", s2, 0).ok());
   ConnectionSlot::Remove("shared");
   SessionPool::CloseAllNonBlocking();   // the CLI's Remove() pooled the slot's old object, as it is meant to
   assert(svc.GetSession(s2, &clone).ok());
   CHECK_EQ(S(clone.slot_name), "");   // reported as unbound at once
   assert(svc.ChangeRemoteDir(s2, "y", false, 0).ok());
   assert(svc.GetSlot("shared", 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.AssignSlotFromSession("shared", s2, 0).ok());
   cli_set_slot("shared", cli_access("ftp", "other.example.com", "carol", "cpw"));
   SessionPool::CloseAllNonBlocking();   // likewise for the CLI's Set() over an existing slot
   assert(svc.ChangeRemoteDir(s2, "z", false, 0).ok());
   assert(svc.GetSlot("shared", &slot).ok());
   CHECK_EQ(S(slot.host), "other.example.com");
   CHECK_EQ(S(slot.user), "carol");   // the CLI's slot was not overwritten
   assert(svc.GetSession(s2, &clone).ok());
   CHECK_EQ(S(clone.slot_name), "");
   assert(svc.AssignSlotFromSession("shared", s2, &slot).ok());   // an explicit assignment does replace it
   CHECK_EQ(S(slot.host), "127.0.0.1");
   assert(svc.DeleteSlot("shared").ok());

   // closing a session leaves its slot in place
   assert(svc.AssignSlotFromSession("kept", s2, 0).ok());
   assert(svc.CloseSession(s2, true).ok());
   assert(svc.GetSlot("kept", &slot).ok());
   CHECK_EQ(S(slot.host), "127.0.0.1");
   assert(svc.GetSession(s2, 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.DeleteSlot("kept").ok());

   // the connection cache (scache)
   assert(svc.CloseSession(s3, true).ok());
   assert(svc.CloseSession(s1, true).ok());
   assert(cached_count(svc) == 0);
   ApiSessionInfo a;
   assert(open_url(svc, "ftp://alice:topsecret@127.0.0.1:2121/pub", &a).ok());
   xstring s4(a.session_id.get());
   ApiSessionInfo h;
   assert(open_url(svc, "http://u:pw@127.0.0.1:8080/app/", &h).ok());
   xstring s5(h.session_id.get());
   assert(svc.CloseSession(s4, false).ok());
   assert(cached_count(svc) == 1);
   {
      xarray_p<ApiCachedSessionEntry> &list = scratch_cache_list();
      assert(svc.ListCachedSessions(list).ok());
      assert(list.count() == 1);
      const ApiCachedSessionEntry &c = *list[0];
      assert(c.pool_index >= 0 && c.pool_index < SessionPool::PoolCapacity());
      CHECK_EQ(S(c.proto), "ftp");
      CHECK_EQ(S(c.host), "127.0.0.1");
      CHECK_EQ(S(c.port), "2121");
      CHECK_EQ(S(c.user), "alice");
      assert(c.has_password && !c.is_connected);
      CHECK_EQ(S(c.connect_url), "ftp://alice:***@127.0.0.1:2121/pub");
      CHECK_EQ(S(c.remote_cwd), "~/pub");
      assert(!cached_contains(c, "topsecret"));
   }
   int idx = -1;
   for(int i = 0; i < SessionPool::PoolCapacity() && idx < 0; i++) {
      if(SessionPool::PeekSession(i))
         idx = i;
   }
   assert(idx >= 0);
   int empty_idx = (idx + 1) % SessionPool::PoolCapacity();
   assert(svc.AdoptCachedSession(-1, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.AdoptCachedSession(SessionPool::PoolCapacity(), 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.AdoptCachedSession(empty_idx, 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.CloseCachedSession(-1).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.CloseCachedSession(SessionPool::PoolCapacity()).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.CloseCachedSession(empty_idx).code == LFTP_API_ERR_NOT_FOUND);
   assert(cached_count(svc) == 1);

   ApiSessionInfo adopted;
   assert(svc.AdoptCachedSession(idx, &adopted).ok());
   xstring s6(adopted.session_id.get());
   assert(strcmp(s6.get(), s4.get()) != 0 && strcmp(s6.get(), s5.get()) != 0);   // ids are never reused
   CHECK_EQ(S(adopted.slot_name), "");
   CHECK_EQ(S(adopted.user), "alice");
   assert(adopted.state == LFTP_API_SESSION_READY);
   CHECK_EQ(S(adopted.remote_cwd), "~/pub");
   assert(!info_contains(adopted, "topsecret"));
   assert(cached_count(svc) == 0);
   assert(svc.AdoptCachedSession(idx, 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.ChangeRemoteDir(s6, "more", false, &adopted).ok());   // an adopted session is a normal one
   CHECK_EQ(S(adopted.remote_cwd), "~/pub/more");

   // recycle again, then close and clear
   assert(svc.CloseSession(s6, false).ok());
   assert(svc.CloseSession(s5, false).ok());
   assert(cached_count(svc) == 2);
   {
      xarray_p<ApiCachedSessionEntry> &list = scratch_cache_list();
      assert(svc.ListCachedSessions(list).ok());
      for(int i = 0; i < list.count(); i++)
         assert(!cached_contains(*list[i], "topsecret") && !cached_contains(*list[i], "pw\"") && list[i]->has_password);
      int first = list[0]->pool_index;
      assert(first != list[1]->pool_index);
      assert(svc.CloseCachedSession(first).ok());
      assert(svc.CloseCachedSession(first).code == LFTP_API_ERR_NOT_FOUND);
   }
   assert(cached_count(svc) == 1);
   int closed = -1;
   assert(svc.ClearCachedSessions(&closed).ok());
   assert(closed == 1);
   assert(cached_count(svc) == 0);
   assert(svc.ClearCachedSessions(&closed).ok() && closed == 0);
   assert(svc.ClearCachedSessions(0).ok());
   assert(svc.DeleteSlot("prod").ok());
   assert(svc.DeleteSlot("second").ok());
   assert(svc.DeleteSlot("stage").ok());
   assert(svc.DeleteSlot("local").ok());
   assert(slot_count(svc) == 0);
}

// Slots and pool entries the CLI made are not trusted: a refusal leaves both untouched.
static void test_foreign_slots_and_cache_entries_are_rechecked()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   assert(policy.ClearAllowedProtocols().ok());
   assert(policy.AddAllowedProtocol("ftp").ok());
   assert(policy.AddAllowedProtocol("file").ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   SessionPool::CloseAllNonBlocking();
   ConnectionSlot::Cleanup();

   cli_set_slot("cli-http", cli_access("http", "127.0.0.1", "u", "pw"));            // protocol not allowed
   cli_set_slot("cli-dash", cli_access("ftp", "-oProxyCommand=evil", "u", "pw"));   // ssh option as host
   cli_set_slot("cli-ctl", cli_access("ftp", "bad\nhost", "u", "pw"));              // control character
   cli_set_slot("cli-good", cli_access("ftp", "127.0.0.1", "u", "gooPw"));
   {
      FileAccess *outside = FileAccess::New("file", 0, 0);
      outside->SetCwd(FileAccess::Path("/etc"));
      cli_set_slot("cli-etc", outside);
      FileAccess *inside = FileAccess::New("file", 0, 0);
      inside->SetCwd(FileAccess::Path(sb.sub("dir_a")));
      cli_set_slot("cli-in", inside);
      FileAccess *relative = FileAccess::New("file", 0, 0);
      relative->SetCwd(FileAccess::Path("dir_a"));
      cli_set_slot("cli-rel", relative);
   }
   assert(slot_count(svc) == 7);

   assert(svc.OpenSessionFromSlot("cli-http", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(!svc.OpenSessionFromSlot("cli-dash", 0).ok());
   assert(!svc.OpenSessionFromSlot("cli-ctl", 0).ok());
   assert(svc.OpenSessionFromSlot("cli-etc", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(!svc.OpenSessionFromSlot("cli-rel", 0).ok());
   assert(session_count(svc) == 0);
   assert(slot_count(svc) == 7);   // the slots stay where they are
   ApiSlotEntry slot;
   assert(svc.GetSlot("cli-dash", &slot).ok());   // and can still be listed, redacted
   CHECK_EQ(S(slot.host), "-oProxyCommand=evil");
   assert(svc.GetSlot("cli-http", &slot).ok());
   assert(strstr(S(slot.connect_url), "u:***@127.0.0.1") != 0);
   assert(!slot_contains(slot, "pw"));
   assert(svc.GetSlot("cli-good", &slot).ok());
   assert(!slot_contains(slot, "gooPw"));

   ApiSessionInfo info;
   assert(svc.OpenSessionFromSlot("cli-good", &info).ok());
   CHECK_EQ(S(info.user), "u");
   assert(!info_contains(info, "gooPw"));
   assert(svc.OpenSessionFromSlot("cli-in", &info).ok());
   CHECK_EQ(S(info.remote_cwd), sb.sub("dir_a"));
   assert(session_count(svc) == 2);

   // assigning or pushing never lets such a slot be fixed up silently, and SetSlotUrl re-validates
   assert(svc.SetSlotUrl("cli-http", "http://127.0.0.1/", 0).code == LFTP_API_ERR_POLICY_DENIED);

   // the connection cache
   FileAccess *p_http = cli_access("http", "127.0.0.1", 0, 0);
   FileAccess *p_dash = cli_access("ftp", "-oProxyCommand=evil", 0, 0);
   FileAccess *p_good = cli_access("ftp", "127.0.0.1", "alice", "poolpw");
   FileAccess *p_ctl = cli_access("ftp", "127.0.0.1", "al\rice", "poolpw");
   int i_http = cli_pool(p_http);
   int i_dash = cli_pool(p_dash);
   int i_good = cli_pool(p_good);
   int i_ctl = cli_pool(p_ctl);
   assert(i_http >= 0 && i_dash >= 0 && i_good >= 0 && i_ctl >= 0);
   assert(cached_count(svc) == 4);   // everything is listed, redacted
   {
      xarray_p<ApiCachedSessionEntry> &list = scratch_cache_list();
      assert(svc.ListCachedSessions(list).ok());
      for(int i = 0; i < list.count(); i++)
         assert(!cached_contains(*list[i], "poolpw"));
   }
   assert(svc.AdoptCachedSession(i_http, 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(!svc.AdoptCachedSession(i_dash, 0).ok());
   assert(!svc.AdoptCachedSession(i_ctl, 0).ok());
   assert(SessionPool::PeekSession(i_http) == p_http);   // the pool is untouched
   assert(SessionPool::PeekSession(i_dash) == p_dash);
   assert(SessionPool::PeekSession(i_ctl) == p_ctl);
   assert(session_count(svc) == 2);
   assert(svc.AdoptCachedSession(i_good, &info).ok());
   CHECK_EQ(S(info.user), "alice");
   assert(SessionPool::PeekSession(i_good) == 0);
   assert(session_count(svc) == 3);
   int closed = 0;
   assert(svc.ClearCachedSessions(&closed).ok());   // a refused entry can still be closed
   assert(closed == 3);

   ConnectionSlot::Cleanup();
}

// FileAccess::New returns an hftp object for ftp/ftps behind an http(s) ftp:proxy; the
// allowlist applies to the class that runs, not only to the scheme that was asked for.
static void test_protocol_substitution_respects_allowlist()
{
   static const char *const schemes[] = {"ftp", "ftps"};
   for(size_t k = 0; k < sizeof(schemes) / sizeof(schemes[0]); k++) {
      const char *scheme = schemes[k];
      xstring url;
      url.setf("%s://u:pw@127.0.0.1:2121/", scheme);
      SessionPool::CloseAllNonBlocking();
      ConnectionSlot::Cleanup();

      FileAccess *probe = FileAccess::New(scheme, "127.0.0.1", 0);
      if(!probe)
         continue;   // this build has no such protocol
      SMTask::Delete(probe);

      assert(ResMgr::Set("ftp:proxy", 0, "http://127.0.0.1:3128") == 0);

      ApiPolicy allow_all;
      allow_all.Seal();
      BookmarkAliasCacheService bm_all(allow_all);
      SessionSlotService all(allow_all, bm_all);

      ApiPolicy only;
      assert(only.ClearAllowedProtocols().ok());
      assert(only.AddAllowedProtocol(scheme).ok());
      only.Seal();
      BookmarkAliasCacheService bm_only(only);
      SessionSlotService svc(only, bm_only);

      // the default allowlist names hftp, so the substituted object opens there
      ApiSessionInfo info;
      assert(open_url(all, url, &info).ok());
      assert(!strcmp(S(info.proto), scheme));
      assert(all.CloseSession(info.session_id.get(), false).ok());

      assert(open_url(svc, url, 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(open_slot(svc, url, "subst", 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(svc.SetSlotUrl("subst2", url, 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(session_count(svc) == 0);
      assert(slot_count(svc) == 0);

      // objects the CLI made: a slot and a pooled session whose class is hftp
      FileAccess *in_slot = cli_access(scheme, "127.0.0.1", "u", "pw");
      assert(!strcmp(in_slot->GetProto(), "hftp") && !strcmp(in_slot->GetVisualProto(), scheme));
      cli_set_slot("subst-cli", in_slot);
      FileAccess *pooled = cli_access(scheme, "127.0.0.1", "u", "poolpw");
      int pool_idx = cli_pool(pooled);
      assert(pool_idx >= 0);

      assert(svc.OpenSessionFromSlot("subst-cli", 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(svc.AdoptCachedSession(pool_idx, 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(SessionPool::PeekSession(pool_idx) == pooled);   // refusal leaves the pool alone
      assert(session_count(svc) == 0);

      assert(all.OpenSessionFromSlot("subst-cli", &info).ok());
      assert(all.CloseSession(info.session_id.get(), false).ok());
      assert(all.AdoptCachedSession(pool_idx, &info).ok());
      assert(all.CloseSession(info.session_id.get(), false).ok());

      // without the proxy the same allowlist opens the scheme
      assert(ResMgr::Set("ftp:proxy", 0, (const char *)0) == 0);
      assert(open_url(svc, url, &info).ok());
      assert(svc.CloseSession(info.session_id.get(), false).ok());

      SessionPool::CloseAllNonBlocking();
      ConnectionSlot::Cleanup();
   }
   assert(ResMgr::Set("ftp:proxy", 0, (const char *)0) == 0);
}

// ConnectionSlot::Set() skips the update when SameLocationAs() is true, and the
// protocols compare different things: every kind of change must still reach the slot.
static void test_slot_propagation_per_protocol()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   ConnectionSlot::Cleanup();

   static const char *const urls[] = {
      "ftp://alice:one@127.0.0.1:2121/pub",
      "http://alice:one@127.0.0.1:8080/app/"
   };
   for(size_t k = 0; k < sizeof(urls) / sizeof(urls[0]); k++) {
      ApiSessionInfo info;
      assert(open_slot(svc, urls[k], "pp", &info).ok());
      xstring id(info.session_id.get());
      ApiSlotEntry slot;
      assert(svc.GetSlot("pp", &slot).ok());
      CHECK_EQ(S(slot.user), "alice");
      const char *before_cwd = S(slot.remote_cwd);
      xstring first_cwd(before_cwd);

      // cwd
      assert(svc.ChangeRemoteDir(id, "sub", false, &info).ok());
      assert(svc.GetSlot("pp", &slot).ok());
      assert(strcmp(S(slot.remote_cwd), first_cwd) != 0);
      CHECK_EQ(S(slot.remote_cwd), S(info.remote_cwd));
      assert(svc.ChangeRemoteDir(id, "..", false, &info).ok());
      assert(svc.GetSlot("pp", &slot).ok());
      CHECK_EQ(S(slot.remote_cwd), S(info.remote_cwd));   // http normalises "/app/" + ".." to "/app"

      // password only
      assert(login_user(svc, id, "alice", "two", false, &info).ok());
      assert(svc.GetSlot("pp", &slot).ok());
      CHECK_EQ(S(slot.user), "alice");
      assert(!strcmp(ConnectionSlot::FindSession("pp")->GetPassword(), "two"));
      assert(!slot_contains(slot, "two") && !slot_contains(slot, "one"));

      // user and password
      assert(login_user(svc, id, "bob", "three", false, &info).ok());
      assert(svc.GetSlot("pp", &slot).ok());
      CHECK_EQ(S(slot.user), "bob");
      assert(!strcmp(ConnectionSlot::FindSession("pp")->GetPassword(), "three"));
      assert(slot.has_password);

      // an empty password is a password change as well
      assert(login_user(svc, id, "bob", "", false, &info).ok());
      assert(svc.GetSlot("pp", &slot).ok());
      assert(!slot.has_password);
      assert(!strcmp(ConnectionSlot::FindSession("pp")->GetUser(), "bob"));
      assert(!ConnectionSlot::FindSession("pp")->GetPassword() || !*ConnectionSlot::FindSession("pp")->GetPassword());

      // anonymous
      assert(svc.AnonymousLoginSession(id, false, &info).ok());
      assert(svc.GetSlot("pp", &slot).ok());
      CHECK_EQ(S(slot.user), "");
      assert(!slot.has_password);
      assert(ConnectionSlot::FindSession("pp")->GetUser() == 0);

      // and back to a login: the slot follows
      assert(login_user(svc, id, "carol", "four", false, &info).ok());
      assert(svc.GetSlot("pp", &slot).ok());
      CHECK_EQ(S(slot.user), "carol");
      assert(!strcmp(ConnectionSlot::FindSession("pp")->GetPassword(), "four"));
      CHECK_EQ(S(slot.connect_url), S(info.connect_url));

      assert(svc.DeleteSlot("pp").ok());
      assert(svc.CloseSession(id, true).ok());
   }

   // file: sessions have no login, but their cwd reaches the slot
   {
      ApiSessionInfo info;
      xstring url;
      url.setf("file://%s", sb.sub("dir_a"));
      assert(open_slot(svc, url, "pf", &info).ok());
      xstring id(info.session_id.get());
      ApiSlotEntry slot;
      assert(svc.GetSlot("pf", &slot).ok());
      CHECK_EQ(S(slot.remote_cwd), sb.sub("dir_a"));
      assert(svc.ChangeRemoteDir(id, "sub", false, &info).ok());
      assert(svc.GetSlot("pf", &slot).ok());
      CHECK_EQ(S(slot.remote_cwd), sb.sub("dir_a/sub"));
      assert(svc.ChangeRemoteDir(id, "/etc", false, 0).code == LFTP_API_ERR_POLICY_DENIED);
      assert(svc.GetSlot("pf", &slot).ok());
      CHECK_EQ(S(slot.remote_cwd), sb.sub("dir_a/sub"));   // a refused cd changes nothing
      assert(login_user(svc, id, "x", "y", false, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(svc.GetSlot("pf", &slot).ok());
      CHECK_EQ(S(slot.remote_cwd), sb.sub("dir_a/sub"));
      assert(svc.DeleteSlot("pf").ok());
      assert(svc.CloseSession(id, true).ok());
   }
   ConnectionSlot::Cleanup();
}

// With verify the slot is bound and written only after the verification succeeded.
static void test_slot_binding_follows_live_verification()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   ConnectionSlot::Cleanup();

   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:timeout", 0, "20");
   (void)ResMgr::Set("ftp:ssl-allow", 0, "no");
   (void)ResMgr::Set("ftp:use-feat", 0, "no");

   MockFtpServer srv;
   xstring base;
   base.setf("127.0.0.1:%d", srv.Port());
   xstring url;
   ApiSlotEntry slot;
   ApiSessionInfo info;

   url.setf("ftp://alice:goodpass@%s/pub", base.get());
   ApiSessionOpenParams p;
   p.url_or_host.set(url);
   p.slot_name.set("live");
   p.verify = true;
   assert(svc.OpenSession(p, &info).ok());
   xstring s1(info.session_id.get());
   assert(info.state == LFTP_API_SESSION_VERIFYING);
   assert(svc.GetSlot("live", 0).code == LFTP_API_ERR_NOT_FOUND);   // not before the server agrees
   wait_state(srv, svc, s1, LFTP_API_SESSION_READY, &info);
   CHECK_EQ(S(info.slot_name), "live");
   assert(svc.GetSlot("live", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "/home/alice/pub");
   CHECK_EQ(S(slot.user), "alice");
   assert(!slot_contains(slot, "goodpass"));

   // a failed verified cd leaves the slot alone, a successful one moves it
   assert(svc.ChangeRemoteDir(s1, "missing", true, 0).ok());
   wait_state(srv, svc, s1, LFTP_API_SESSION_ERROR, &info);
   CHECK_EQ(S(info.slot_name), "live");
   assert(svc.GetSlot("live", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "/home/alice/pub");
   assert(svc.ChangeRemoteDir(s1, "releases", true, 0).ok());
   assert(svc.GetSlot("live", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "/home/alice/pub");   // still not final
   wait_state(srv, svc, s1, LFTP_API_SESSION_READY, &info);
   assert(svc.GetSlot("live", &slot).ok());
   CHECK_EQ(S(slot.remote_cwd), "/home/alice/pub/releases");

   // a failed verified login: the slot keeps the old credentials and the session rolls back to them
   assert(login_user(svc, s1, "alice", "wrongagain", true, 0).ok());
   assert(svc.GetSlot("live", &slot).ok());
   CHECK_EQ(S(slot.user), "alice");
   wait_state(srv, svc, s1, LFTP_API_SESSION_ERROR, &info);
   assert(svc.GetSlot("live", &slot).ok());
   CHECK_EQ(S(slot.user), "alice");
   CHECK_EQ(S(slot.remote_cwd), "/home/alice/pub/releases");
   assert(!strcmp(ConnectionSlot::FindSession("live")->GetPassword(), "goodpass"));
   CHECK_EQ(S(info.slot_name), "live");
   // a successful one moves it
   assert(login_user(svc, s1, "bob", "bobpass", true, 0).ok());
   wait_state(srv, svc, s1, LFTP_API_SESSION_READY, &info);
   assert(svc.GetSlot("live", &slot).ok());
   CHECK_EQ(S(slot.user), "bob");
   CHECK_EQ(S(slot.remote_cwd), "/home/bob");
   assert(!strcmp(ConnectionSlot::FindSession("live")->GetPassword(), "bobpass"));

   // assigning a session that is still verifying is a conflict
   assert(svc.ChangeRemoteDir(s1, ".", true, 0).ok());
   assert(svc.AssignSlotFromSession("other", s1, 0).code == LFTP_API_ERR_CONFLICT);
   assert(svc.GetSlot("other", 0).code == LFTP_API_ERR_NOT_FOUND);
   wait_state(srv, svc, s1, LFTP_API_SESSION_READY, &info);

   // a failed opening verification binds nothing and writes nothing
   url.setf("ftp://alice:badpass@%s/", base.get());
   p.url_or_host.set(url);
   p.slot_name.set("never");
   assert(svc.OpenSession(p, &info).ok());
   xstring s2(info.session_id.get());
   wait_state(srv, svc, s2, LFTP_API_SESSION_ERROR, &info);
   CHECK_EQ(S(info.slot_name), "");
   assert(svc.GetSlot("never", 0).code == LFTP_API_ERR_NOT_FOUND);
   assert(slot_count(svc) == 1);
   // ... and a later successful cd does not bind it either
   assert(svc.ChangeRemoteDir(s2, "x", false, &info).ok());
   assert(svc.GetSlot("never", 0).code == LFTP_API_ERR_NOT_FOUND);

   // closing the session mid-verification before it was bound leaves no slot behind
   srv.stall_pass = true;
   url.setf("ftp://alice:goodpass@%s/pub", base.get());
   p.url_or_host.set(url);
   p.slot_name.set("aborted");
   assert(svc.OpenSession(p, &info).ok());
   xstring s3(info.session_id.get());
   pump_n(srv, svc, 200);
   assert(svc.CloseSession(s3, false).ok());
   assert(svc.GetSlot("aborted", 0).code == LFTP_API_ERR_NOT_FOUND);
   srv.stall_pass = false;
   assert(svc.CloseSession(s1, true).ok());
   assert(svc.CloseSession(s2, true).ok());
   wait_clients(srv, svc, 0);
   assert(svc.GetSlot("live", &slot).ok());   // the slot outlives its session
   assert(svc.DeleteSlot("live").ok());
   ConnectionSlot::Cleanup();
}

// ---------------------------------------------------------------------------
// Review round 1 regressions
// ---------------------------------------------------------------------------

static int pool_occupied()
{
   int n = 0;
   for(int i = 0; i < SessionPool::PoolCapacity(); i++) {
      if(SessionPool::PeekSession(i))
         n++;
   }
   return n;
}

static void test_cd_refuses_url_forms_without_expanding_them()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   lftp_bookmarks.Add("loop", "bm:loop");   // a bookmark that names itself: ParsedURL recurses without end

   ApiSessionInfo info;
   assert(open_url(svc, "ftp://alice:pw@127.0.0.1:2121/pub", &info).ok());
   xstring ftp_id(info.session_id.get());
   xstring file_url("file://");
   file_url.append(sb.root.get());
   assert(open_url(svc, file_url, &info).ok());
   xstring file_id(info.session_id.get());

   static const char *const refused[] = {
      "bm:loop", "bm:loop/x", "BM:loop", "Bm:loop", "slot:x", "SLOT:x", "slot://x", "file:/etc", "FILE:///etc",
      "ftp://h/x", "HTTP://h/x"
   };
   for(size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
      ApiStatus a = svc.ChangeRemoteDir(ftp_id, refused[i], false, 0);
      assert(a.code == LFTP_API_ERR_INVALID_ARGUMENT);
      ApiStatus b = svc.ChangeRemoteDir(file_id, refused[i], false, 0);
      assert(b.code == LFTP_API_ERR_INVALID_ARGUMENT);
      ApiStatus c = svc.ChangeRemoteDir(ftp_id, refused[i], true, 0);
      assert(c.code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   // an ordinary relative directory that merely contains a colon still works
   assert(svc.ChangeRemoteDir(ftp_id, "a:b", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "~/pub/a:b");
   assert(svc.ChangeRemoteDir(ftp_id, "x/bm:loop", false, &info).ok());
   lftp_bookmarks.Remove("loop");
}

static void test_remote_cwd_redaction_and_plain_paths()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);

   ApiSessionInfo info;
   assert(open_url(svc, "ftp://alice:pw@127.0.0.1:2121/", &info).ok());
   xstring id(info.session_id.get());
   static const char *const plain[] = { "~", "~/pub", "/a b/c:d", "/x@y", "/plain" };
   for(size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
      assert(svc.ChangeRemoteDir(id, plain[i], false, &info).ok());
      CHECK_EQ(S(info.remote_cwd), plain[i]);
   }
   assert(svc.ChangeRemoteDir(id, "~/pub", false, &info).ok());
   assert(svc.ChangeRemoteDir(id, ".", false, &info).ok());
   CHECK_EQ(S(info.remote_cwd), "~/pub");

   // a nested URL whose password contains a space is masked like connect_url masks it
   // (a server's PWD reply or a borrower sets the cwd without the "//" collapsing that cd does)
   FileAccess *fa = 0;
   assert(svc.BorrowSessionFileAccess(id, &fa).ok());
   fa->SetCwd(FileAccess::Path("/a/next=ftp://u:p w@h/x"));
   assert(svc.GetSession(id, &info).ok());
   assert(!strstr(S(info.remote_cwd), "p w"));
   assert(!strstr(S(info.remote_cwd), "w@h"));
   assert(strstr(S(info.remote_cwd), "***") != 0);
   assert(!info_contains(info, "p w"));
}

static void test_borrow_refuses_an_object_left_open()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);

   ApiSessionInfo info;
   assert(open_url(svc, "ftp://alice:pw@127.0.0.1:2121/", &info).ok());
   xstring id(info.session_id.get());
   FileAccess *fa = 0;
   assert(svc.BorrowSessionFileAccess(id, &fa).ok());
   fa->Open("/x", FileAccess::CHANGE_DIR);
   assert(fa->IsOpen());
   FileAccess *again = 0;
   assert(svc.BorrowSessionFileAccess(id, &again).code == LFTP_API_ERR_CONFLICT);
   assert(again == 0);
   fa->Close();
   assert(svc.BorrowSessionFileAccess(id, &again).ok() && again == fa);
}

static void test_http_cwd_url_after_login()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);

   ApiSessionInfo info;
   assert(open_url(svc, "http://alice:one@127.0.0.1:8080/app/", &info).ok());
   xstring id(info.session_id.get());
   assert(login_user(svc, id, "bob", "two", false, &info).ok());
   FileAccess *fa = 0;
   assert(svc.BorrowSessionFileAccess(id, &fa).ok());
   assert(fa->GetCwd().url != 0);
   CHECK_EQ(fa->GetCwd().url, "http://127.0.0.1:8080/");
   assert(!strstr(fa->GetCwd().url, "bob") && !strstr(fa->GetCwd().url, "two"));
   assert(svc.AnonymousLoginSession(id, false, &info).ok());
   assert(fa->GetCwd().url != 0);
   CHECK_EQ(fa->GetCwd().url, "http://127.0.0.1:8080/");
   assert(svc.ChangeRemoteDir(id, "sub", false, &info).ok());
   CHECK_EQ(fa->GetCwd().url, "http://127.0.0.1:8080/sub/");
   CHECK_EQ(S(info.remote_cwd), "/sub");
}

static void test_slot_changes_never_feed_the_connection_cache()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   SessionPool::CloseAllNonBlocking();
   ConnectionSlot::Cleanup();
   int base = pool_occupied();
   assert(base == 0);

   ApiSessionInfo info;
   assert(open_slot(svc, "ftp://alice:firstsecret@127.0.0.1:2121/pub", "prod", &info).ok());
   xstring s1(info.session_id.get());
   CHECK_EQ(S(info.slot_name), "prod");

   // a bound cd moves the slot's directory without making a clone
   for(int i = 0; i < 6; i++) {
      assert(svc.ChangeRemoteDir(s1, i % 2 ? "up" : "down", false, 0).ok());
      assert(pool_occupied() == base);
   }
   ApiSlotEntry slot;
   assert(svc.GetSlot("prod", &slot).ok());
   assert(svc.GetSession(s1, &info).ok());
   CHECK_EQ(S(slot.remote_cwd), S(info.remote_cwd));

   // a bound login change replaces the slot's login
   assert(login_user(svc, s1, "bob", "secondsecret", false, &info).ok());
   assert(pool_occupied() == base);
   assert(svc.GetSlot("prod", &slot).ok());
   CHECK_EQ(S(slot.user), "bob");
   assert(!strcmp(ConnectionSlot::FindSession("prod")->GetPassword(), "secondsecret"));

   // SetSlotUrl over an existing slot
   assert(svc.SetSlotUrl("prod", "ftp://carol:thirdsecret@127.0.0.1:2121/x", &slot).ok());
   assert(pool_occupied() == base);
   CHECK_EQ(S(slot.user), "carol");
   assert(svc.SetSlotUrl("prod", "ftp://carol:thirdsecret@127.0.0.1:2121/y", &slot).ok());   // same login
   assert(pool_occupied() == base);

   // re-assigning the slot from another session
   ApiSessionInfo other;
   assert(open_url(svc, "ftp://dave:fourthsecret@127.0.0.1:2121/", &other).ok());
   xstring s2(other.session_id.get());
   assert(svc.AssignSlotFromSession("prod", s2, &slot).ok());
   assert(pool_occupied() == base);
   CHECK_EQ(S(slot.user), "dave");

   // deleting
   assert(svc.DeleteSlot("prod").ok());
   assert(pool_occupied() == base);
   assert(cached_count(svc) == 0);

   // nothing that was replaced or deleted can be adopted
   assert(svc.AssignSlotFromSession("again", s2, 0).ok());
   assert(svc.DeleteSlot("again").ok());
   assert(pool_occupied() == base);
   assert(svc.CloseSession(s2, true).ok());
   assert(svc.CloseSession(s1, true).ok());
   ConnectionSlot::Cleanup();
   assert(pool_occupied() == base);
}

static int observed_task_count(lftp_api_ctx_t *observer)
{
   lftp_api_system_info_t info;
   memset(&info, 0, sizeof(info));
   assert(lftp_api_system_get_info(observer, &info) == LFTP_API_OK);
   return info.active_sm_tasks;
}

// With ftp:use-quit on, ~Connection of a connected session queues its buffers (they may hold
// PASS bytes) behind the position of the running garbage pass, so the destroy of a context
// must collect until a pass deletes nothing.
static void test_ctx_destroy_drains_garbage_of_a_connected_session()
{
   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:timeout", 0, "20");
   (void)ResMgr::Set("ftp:ssl-allow", 0, "no");
   (void)ResMgr::Set("ftp:use-feat", 0, "no");
   (void)ResMgr::Set("ftp:use-quit", 0, "yes");
   // the directory check stores a clone of the session in the listing cache, which outlives the context
   (void)ResMgr::Set("cache:enable", 0, "no");

   MockFtpServer srv;
   lftp_api_ctx_t *observer = lftp_api_ctx_create();
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(observer != 0 && ctx != 0);
   (void)lftp_api_ctx_step(observer);
   int before = observed_task_count(observer);

   xstring url;
   url.setf("ftp://alice:goodpass@127.0.0.1:%d/pub", srv.Port());
   lftp_api_session_open_params_t p;
   memset(&p, 0, sizeof(p));
   p.url_or_host = url;
   p.verify = 1;
   lftp_api_session_info_t *info = 0;
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
   xstring sid(info->session_id);
   lftp_api_session_info_free(info);
   info = 0;

   bool ready = false;
   for(int i = 0; i < PUMP_LIMIT && !ready; i++) {
      srv.Step();
      (void)lftp_api_ctx_step(ctx);
      srv.Step();
      usleep(300);
      assert(lftp_api_session_get(ctx, sid, &info) == LFTP_API_OK);
      assert(info->state == LFTP_API_SESSION_VERIFYING || info->state == LFTP_API_SESSION_READY);
      ready = info->state == LFTP_API_SESSION_READY;
      if(ready)
         assert(info->is_connected);
      lftp_api_session_info_free(info);
      info = 0;
   }
   if(!ready)
      fail_wait("a connected session");
   assert(srv.OpenClients() == 1);
   assert(observed_task_count(observer) > before);

   lftp_api_ctx_destroy(ctx);
   // no Step() or Schedule() ran in between
   if(observed_task_count(observer) != before) {
      (void)fprintf(stderr, "api-sessions: %d tasks after destroy, %d before\n", observed_task_count(observer), before);
      abort();
   }
   lftp_api_ctx_destroy(observer);
   (void)ResMgr::Set("cache:enable", 0, "yes");
   for(int i = 0; i < 20; i++)
      srv.Step();
   SessionPool::CloseAllNonBlocking();
}

// ---------------------------------------------------------------------------
// Milestone 3, Task 1: operation clones and credentials in the global caches
// ---------------------------------------------------------------------------

static int cache_entries()
{
   int n = -1;
   FileAccess::cache->GetStats(0, &n, 0, 0);
   return n;
}

// What an operation does: the cache keeps a copy of the login its clone used.
static void cache_through_clone(SessionSlotService &svc, const char *id)
{
   FileAccess *raw = 0;
   assert(svc.CloneForOperation(id, &raw).ok());
   SMTaskRef<FileAccess> clone(raw);
   int before = cache_entries();
   FileAccess::cache->SetDirectory(clone, "x", true);
   assert(cache_entries() == before + 1);
}

static void test_clone_for_operation()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);

   ApiSessionInfo info;
   assert(open_url(svc, "ftp://alice:pw@127.0.0.1:2121/", &info).ok());
   xstring id(info.session_id.get());
   assert(svc.ChangeRemoteDir(id, "sub", false, 0).ok());

   FileAccess *borrowed = 0;
   assert(svc.BorrowSessionFileAccess(id, &borrowed).ok());
   FileAccess *raw = 0;
   assert(svc.CloneForOperation(id, &raw).ok());
   assert(raw != 0 && raw != borrowed);
   SMTaskRef<FileAccess> clone(raw);   // the caller owns it, reference count 0 before this
   CHECK_EQ(clone->GetUser(), "alice");
   CHECK_EQ(clone->GetPassword(), "pw");
   CHECK_EQ(clone->GetHostName(), "127.0.0.1");
   CHECK_EQ(clone->GetCwd().path.get(), borrowed->GetCwd().path.get());
   assert(strstr(clone->GetCwd().path.get(), "sub") != 0);
   assert(clone->RedirectsRestricted());
   assert(!borrowed->RedirectsRestricted());   // only the clone is restricted

   // the clone is independent: a cd on the session does not move it
   assert(svc.ChangeRemoteDir(id, "sub2", false, 0).ok());
   assert(strstr(clone->GetCwd().path.get(), "sub2") == 0);

   // and survives the session
   assert(svc.CloseSession(id, true).ok());
   CHECK_EQ(clone->GetUser(), "alice");
   assert(svc.CloneForOperation(id, &raw).code == LFTP_API_ERR_NOT_FOUND);
   assert(raw == 0);

   // unknown id, no id, no output pointer
   assert(svc.CloneForOperation("s999", &raw).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.CloneForOperation("", &raw).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(raw == 0);
   assert(open_url(svc, "ftp://alice:pw@127.0.0.1:2121/", &info).ok());
   assert(svc.CloneForOperation(info.session_id.get(), 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

   // a session that is verifying gives CONFLICT and nothing is cloned
   ApiSessionInfo ver;
   open_verified(svc, "ftp://alice:pw@127.0.0.1:2121/", &ver);
   assert(ver.state == LFTP_API_SESSION_VERIFYING);
   raw = clone.get_non_const();   // must be reset to NULL by the failing call
   assert(svc.CloneForOperation(ver.session_id.get(), &raw).code == LFTP_API_ERR_CONFLICT);
   assert(raw == 0);
   assert(svc.CloseSession(ver.session_id.get(), true).ok());

   // an SFTP server chooses the directory it reports: a control character is refused
   FileAccess *fa = 0;
   assert(svc.BorrowSessionFileAccess(info.session_id.get(), &fa).ok());
   fa->SetCwd(FileAccess::Path("/a\nb"));
   assert(svc.CloneForOperation(info.session_id.get(), &raw).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(raw == 0);
   fa->SetCwd(FileAccess::Path("/a b"));
   assert(svc.CloneForOperation(info.session_id.get(), &raw).ok());
   SMTaskRef<FileAccess> second(raw);
   assert(svc.CloseSession(info.session_id.get(), true).ok());

   // a file: session is cloned too, with its confined directory
   xstring file_url;
   file_url.setf("file://%s", sb.sub("dir_a"));
   assert(open_url(svc, file_url, &info).ok());
   assert(svc.CloneForOperation(info.session_id.get(), &raw).ok());
   SMTaskRef<FileAccess> local(raw);
   CHECK_EQ(local->GetProto(), "file");
   CHECK_EQ(local->GetCwd().path.get(), sb.sub("dir_a"));
   assert(local->RedirectsRestricted());
}

// Protocol policy applies to the class that runs: a session the policy would
// refuse cannot be cloned.
static void test_clone_for_operation_protocol_policy()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   assert(policy.ClearAllowedProtocols().ok());
   assert(policy.AddAllowedProtocol("ftp").ok());
   assert(policy.AddAllowedProtocol("file").ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   SessionPool::CloseAllNonBlocking();
   ConnectionSlot::Cleanup();

   ApiSessionInfo info;
   assert(open_url(svc, "ftp://alice:pw@127.0.0.1:2121/", &info).ok());
   FileAccess *raw = 0;
   assert(svc.CloneForOperation(info.session_id.get(), &raw).ok());
   SMTaskRef<FileAccess> ok_clone(raw);

   FileAccess *fa = 0;
   assert(svc.BorrowSessionFileAccess(info.session_id.get(), &fa).ok());
   fa->SetVisualProto("http");   // a protocol the allowlist does not name: ftp is allowed, http is not
   raw = ok_clone.get_non_const();   // must be reset to NULL by the failing call
   assert(svc.CloneForOperation(info.session_id.get(), &raw).code == LFTP_API_ERR_POLICY_DENIED);
   assert(raw == 0);
   fa->SetVisualProto("ftp");
   assert(svc.CloneForOperation(info.session_id.get(), &raw).ok());
   SMTaskRef<FileAccess> again(raw);
}

// Cached listings (and HTTP challenges) hold a copy of the login. They end with the
// session that made them, however it ends.
static void test_cache_credentials_end_with_the_session()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   FileAccess::cache->Flush();
   SessionPool::CloseAllNonBlocking();
   assert(cache_entries() == 0);

   static const char *const url = "ftp://alice:pw@127.0.0.1:2121/";
   ApiSessionInfo info;
   {
      SessionSlotService svc(policy, bm);
      assert(open_url(svc, url, &info).ok());
      cache_through_clone(svc, info.session_id.get());
      assert(svc.CloseSession(info.session_id.get(), true).ok());
      assert(cache_entries() == 0);

      assert(open_url(svc, url, &info).ok());
      cache_through_clone(svc, info.session_id.get());
      assert(svc.CloseSession(info.session_id.get(), false).ok());   // pooled on purpose
      assert(cache_entries() == 0);
      SessionPool::CloseAllNonBlocking();

      // a new login
      assert(open_url(svc, url, &info).ok());
      cache_through_clone(svc, info.session_id.get());
      assert(svc.LoginSession(info.session_id.get(), "alice", "other", false, 0).ok());
      assert(cache_entries() == 0);
      cache_through_clone(svc, info.session_id.get());   // the new login caches again, under its own password
      assert(svc.AnonymousLoginSession(info.session_id.get(), false, 0).ok());
      assert(cache_entries() == 0);

      // the service ends with a session still open
      assert(open_url(svc, url, &info).ok());
      cache_through_clone(svc, info.session_id.get());
      // the service goes out of scope with the session open
   }
   assert(cache_entries() == 0);

   // a session on another site keeps its entries when a different one is closed
   {
      SessionSlotService svc(policy, bm);
      ApiSessionInfo a;
      ApiSessionInfo b;
      assert(open_url(svc, url, &a).ok());
      assert(open_url(svc, "ftp://alice:pw@127.0.0.2:2121/", &b).ok());
      cache_through_clone(svc, a.session_id.get());
      FileAccess *raw = 0;
      assert(svc.CloneForOperation(b.session_id.get(), &raw).ok());
      SMTaskRef<FileAccess> clone_b(raw);
      FileAccess::cache->SetDirectory(clone_b, "x", true);
      assert(cache_entries() == 2);
      assert(svc.CloseSession(a.session_id.get(), true).ok());
      assert(cache_entries() == 1);
      assert(svc.CloseSession(b.session_id.get(), true).ok());
      assert(cache_entries() == 0);
   }
   SessionPool::CloseAllNonBlocking();
   SMTask::CollectGarbage();
}

// Carried forward from Milestone 2: an option-like user name must not reach
// ssh through a slot or a pool entry the CLI made.
static void test_foreign_entries_with_option_like_user()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   assert(policy.ClearAllowedProtocols().ok());
   assert(policy.AddAllowedProtocol("sftp").ok());
   assert(policy.AddAllowedProtocol("fish").ok());
   assert(policy.AddAllowedProtocol("ftp").ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   SessionPool::CloseAllNonBlocking();
   ConnectionSlot::Cleanup();

   static const char *const schemes[] = {"sftp", "fish"};
   for(size_t k = 0; k < sizeof(schemes) / sizeof(schemes[0]); k++) {
      const char *scheme = schemes[k];
      FileAccess *probe = FileAccess::New(scheme, "127.0.0.1", 0);
      if(!probe)
         continue;   // this build has no such protocol
      SMTask::Delete(probe);

      xstring slot;
      slot.setf("cli-%s-dash", scheme);
      cli_set_slot(slot, cli_access(scheme, "127.0.0.1", "-oProxyCommand=evil", "pw"));
      FileAccess *pooled = cli_access(scheme, "127.0.0.1", "-oProxyCommand=evil", "poolpw");
      int idx = cli_pool(pooled);
      assert(idx >= 0);
      int slots_before = slot_count(svc);

      ApiStatus st = svc.OpenSessionFromSlot(slot, 0);
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(status_contains(st, "user"));
      st = svc.AdoptCachedSession(idx, 0);
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(status_contains(st, "user"));

      // slot and pool entry are untouched, and no session was made
      assert(session_count(svc) == 0);
      assert(slot_count(svc) == slots_before);
      const FileAccess *stored = ConnectionSlot::FindSession(slot);
      assert(stored != 0);
      CHECK_EQ(stored->GetUser(), "-oProxyCommand=evil");
      assert(SessionPool::PeekSession(idx) == pooled);
      SessionPool::CloseAllNonBlocking();
   }

   // ftp runs no command, so the same user name is only a name there
   cli_set_slot("cli-ftp-dash", cli_access("ftp", "127.0.0.1", "-oProxyCommand=evil", "pw"));
   ApiSessionInfo info;
   assert(svc.OpenSessionFromSlot("cli-ftp-dash", &info).ok());
   CHECK_EQ(S(info.user), "-oProxyCommand=evil");
   FileAccess *pooled_ftp = cli_access("ftp", "127.0.0.1", "-oProxyCommand=evil", "poolpw");
   int idx = cli_pool(pooled_ftp);
   assert(idx >= 0);
   assert(svc.AdoptCachedSession(idx, &info).ok());
   assert(session_count(svc) == 2);

   SessionPool::CloseAllNonBlocking();
   ConnectionSlot::Cleanup();
}

// A listing error read from the cache keeps its status: GetFileInfo::ErrorCode
// is the status the listing failed with, not OK.
static void test_cached_listing_error_keeps_its_code()
{
   assert(ResMgr::Set("cache:enable", 0, "yes") == 0);
   FileAccess::cache->Flush();
   SessionPool::CloseAllNonBlocking();

   ParsedURL u("ftp://127.0.0.1:2121/", true);
   FileAccessRef fa(FileAccess::New(&u));
   assert(fa != 0);

   // "x" is known to be a directory, and listing it failed with NO_FILE
   FileAccess::cache->SetDirectory(fa, "x", true);
   FileAccess::Path home(fa->GetCwd());
   fa->Chdir("x", false);
   const char *const text = "550 no such directory";
   FileAccess::cache->Add(fa, "", FileAccess::MP_LIST, FileAccess::NO_FILE, text, (int)strlen(text));
   FileAccess::cache->Add(fa, "", FileAccess::LONG_LIST, FileAccess::NO_FILE, text, (int)strlen(text));
   fa->Close();
   fa->SetCwd(home);

   SMTaskRef<GetFileInfo> gfi(new GetFileInfo(fa, "x", false));
   gfi->UseCache(true);
   for(int i = 0; i < 100 && !gfi->Done(); i++)
      SMTask::Schedule();
   assert(gfi->Done());
   assert(gfi->Error());
   assert(strstr(gfi->ErrorText(), "[cached]") != 0);
   if(gfi->ErrorCode() != FileAccess::NO_FILE) {
      (void)fprintf(stderr, "api-sessions: cached listing error code %d, want %d\n", gfi->ErrorCode(), (int)FileAccess::NO_FILE);
      abort();
   }
   gfi = 0;
   FileAccess::cache->Flush();
}

// RedactForSession(): the text is one token, so a space or a '/' in it does not
// end a URL or a password in it.
static void test_redact_for_session()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);

   // the session's own password: none, plain, with a space, with URL delimiters
   static const char *const passwords[] = { 0, "s3cr3t", "my pw", "a/b@c" };
   xstring ids[4];
   for(int i = 0; i < 4; i++) {
      ApiSessionOpenParams p;
      p.url_or_host.set("ftp://127.0.0.1:1");
      if(passwords[i]) {
         p.user.set("alice");
         p.password.set(passwords[i]);
         p.has_password = true;
      }
      ApiSessionInfo info;
      const ApiStatus st = svc.OpenSession(p, &info);
      if(!st.ok())
         (void)fprintf(stderr, "api-sessions: open %d: %d %s %s\n", i, static_cast<int>(st.code), S(st.message.get()), "");
      assert(st.ok());
      ids[i].set(S(info.session_id));
   }
   static const struct { int session; const char *in, *out; } cases[] = {
      { 1, "", "" },
      { 1, "d/ftp://bob:a/b@c/d e@h/p", "d/ftp://bob:***@h/p" },
      { 0, "d/ftp://bob:a/b@c/d e@h/p", "d/ftp://bob:***@h/p" },
      { 1, "d/ftp://bob:s3cr3t/b@c/d e@h/p", "d/ftp://bob:***@h/p" },
      // no IPv6 address is told from the encoded form: with a later '@', the
      // colons of one are read as the start of a password (masked more than needed)
      { 1, "ftp://[::1]/pub/a@b", "ftp://[:***@b" },
      { 1, "ftp://[::1]:21/pub/a@b", "ftp://[:***@b" },
      { 1, "ftp://[fe80::1%eth0]:21/a@b", "ftp://[fe80:***@b" },
      { 1, "http://[::ffff:127.0.0.1]/x y@z", "http://[:***@z" },
      { 1, "ftp://[a::b]/c@h", "ftp://[a:***@h" },
      { 1, "ftp://[a::b]:12/secret@h", "ftp://[a:***@h" },
      { 1, "ftp://[a::%hunter2]/c@h", "ftp://[a:***@h" },
      // without a later '@' they stay readable
      { 1, "ftp://[::1]/pub/a", "ftp://[::1]/pub/a" },
      { 1, "ftp://[fe80::1%eth0]:21/pub x", "ftp://[fe80::1%eth0]:21/pub x" },
      { 0, "ftp://[2001:db8::2] failed", "ftp://[2001:db8::2] failed" },
      { 1, "ftp://u:pw@[::1]:21/p", "ftp://u:***@[::1]:21/p" },
      { 1, "ftp://u@[::1]:21/p", "ftp://u@[::1]:21/p" },
      // a '[' that does not start an address is a part of a user name
      { 1, "ftp://[u:pa/ss@h/p", "ftp://[u:***@h/p" },
      { 1, "ftp://[x]:pa/ss@h", "ftp://[x]:***@h" },
      { 1, "ftp://[::1]:pa/ss@h", "ftp://[:***@h" },
      { 1, "ftp://[a::?]/c@h", "ftp://[a:***@h" },   // encoded text is never tested for IPv6
      { 1, "ftp://[a::[x]/c@h", "ftp://[a:***@h" },
      { 1, "x-s3cr3t-y", "x-***-y" },
      { 1, "ftp://alice:s3cr3t@h/p", "ftp://alice:***@h/p" },
      { 2, "ftp://alice:my pw@h/p", "ftp://alice:***@h/p" },
      { 2, "ftp://alice:my%20pw@h/p", "ftp://alice:***@h/p" },
      { 2, "my pw and my%20pw", "*** and ***" },
      { 3, "ftp://alice:a/b@c@h/p", "***" },
      { 3, "x a%2Fb%40c y", "x *** y" },
      // not URLs, but masked: the scan sees the encoded form, where "]" is "%5D"
      { 1, "]://u:pw@h", "]://u:***@h" },
      { 1, "a+://u:pw@h", "a+://u:***@h" },
      { 1, "ftp://bob:a@b/c@h", "ftp://bob:***@b/c@h" },
      { 1, "ftp://bob:a/b@h", "ftp://bob:***@h" },
      { 1, "ftp://bob:a%2Fb%40c@h", "ftp://bob:***@h" },
      { 1, "ftp://b%40b:pw@h", "ftp://b%40b:***@h" },
      { 1, "ftp://a:one@h1/ ftp://b:two@h2/", "ftp://a:***@h1/ ftp://b:***@h2/" },
      { 1, "ftp://h1 ftp://b:two@h2", "ftp://h1 ftp://b:***@h2" },
      { 1, "http://sso/l?next=ftp://u:pw@h/&r=ftp://v:pq@i/", "http://sso/l?next=ftp://u:***@h/&r=ftp://v:***@i/" },
      { 1, "http://sso/l?next=ftp://u:p w/q@h/", "http://sso/l?next=ftp://u:***@h/" },
      { 0, "x:y@z d/ftp://h:21/a b@c 100% #?&+[]", "x:y@z d/ftp://h:21/a b@c 100% #?&+[]" }
   };
   int bad = 0;
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      xstring_c out;
      assert(svc.RedactForSession(ids[cases[i].session], cases[i].in, out).ok());
      if(strcmp(out.get(), cases[i].out) != 0) {
         (void)fprintf(stderr, "api-sessions: redact \"%s\" gives \"%s\", want \"%s\"\n", cases[i].in, out.get(),
                       cases[i].out);
         bad++;
      }
   }
   assert(bad == 0);
}

// ---------------------------------------------------------------------------
// A bookmark's login and its port, the limit on sessions, ssh user names and
// the length of strings
// ---------------------------------------------------------------------------

static void live_ftp_settings()
{
   (void)ResMgr::Set("net:max-retries", 0, "1");
   (void)ResMgr::Set("net:timeout", 0, "20");
   (void)ResMgr::Set("ftp:ssl-allow", 0, "no");
   (void)ResMgr::Set("ftp:use-feat", 0, "no");
}

// Opens the bookmark (or host) `name`; a NULL port, user or password is not given.
static ApiStatus open_saved(SessionSlotService &svc, const char *name, const char *port, const char *user = 0,
                            const char *pass = 0, bool verify = false, ApiSessionInfo *out = 0)
{
   ApiSessionOpenParams p;
   p.url_or_host.set(name);
   p.port.set(port);
   p.user.set(user);
   if(pass) {
      p.password.set(pass);
      p.has_password = true;
   }
   p.verify = verify;
   return svc.OpenSession(p, out);
}

static void expect_port_refusal(const ApiStatus &st)
{
   if(st.code != LFTP_API_ERR_INVALID_ARGUMENT)
      (void)fprintf(stderr, "expected a refused port, got %d \"%s\"\n", static_cast<int>(st.code), S(st.message));
   assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK_EQ(S(st.field), "port");
   CHECK_EQ(S(st.message), "a bookmark's login can only be used with its own port");
}

static const char *slot_password(const char *slot)
{
   const FileAccess *fa = ConnectionSlot::FindSession(slot);
   assert(fa != 0);
   return fa->GetPassword() ? fa->GetPassword() : "";
}

static void test_saved_password_stays()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   SessionPool::CloseAllNonBlocking();
   ConnectionSlot::Cleanup();
   live_ftp_settings();

   MockFtpServer home;    // the port of the bookmark
   MockFtpServer other;   // another port of the same host
   xstring url, home_port, other_port;
   home_port.setf("%d", home.Port());
   other_port.setf("%d", other.Port());
   url.setf("ftp://alice:goodpass@127.0.0.1:%d", home.Port());
   assert(bm.SetBookmark("saved-login", url, true).ok());

   // another port: refused before anything is connected, whether or not the
   // call repeats the bookmark's user
   ApiSessionInfo info;
   ApiStatus st = open_saved(svc, "saved-login", other_port, 0, 0, true, &info);
   pump_n(other, svc, 200);
   expect_port_refusal(st);
   assert(!status_contains(st, "goodpass") && !status_contains(st, "alice") && !status_contains(st, home_port));
   expect_port_refusal(open_saved(svc, "saved-login", other_port, "alice", 0, true));
   pump_n(other, svc, 200);
   assert(other.accepted == 0);
   assert(info.session_id.get() == 0);
   assert(session_count(svc) == 0);

   // the port of the bookmark written out is the same port
   assert(open_saved(svc, "saved-login", home_port, 0, 0, true, &info).ok());
   wait_state(home, svc, info.session_id, LFTP_API_SESSION_READY, &info);
   assert(info.has_password);
   assert(home.Saw("PASS goodpass"));
   assert(svc.CloseSession(info.session_id, true).ok());

   // the call's own password may go to any port, with its user or the bookmark's
   assert(open_saved(svc, "saved-login", other_port, "bob", "bobpass", true, &info).ok());
   wait_state(other, svc, info.session_id, LFTP_API_SESSION_READY, &info);
   assert(other.Saw("PASS bobpass"));
   // and a later login brings its own as well
   assert(login_user(svc, info.session_id, "carol", "p%0aw", false, &info).ok());
   assert(svc.AnonymousLoginSession(info.session_id, false, &info).ok());
   assert(!info.has_password);
   assert(svc.CloseSession(info.session_id, true).ok());
   assert(open_saved(svc, "saved-login", other_port, 0, "typed-here", false, &info).ok());
   CHECK_EQ(S(info.user), "alice");
   assert(svc.CloseSession(info.session_id, true).ok());

   // anonymous does not take a bookmark that has a user
   {
      ApiSessionOpenParams p;
      p.url_or_host.set("saved-login");
      p.port.set(other_port);
      p.anonymous = true;
      st = svc.OpenSession(p, 0);
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      CHECK_EQ(S(st.field), "anonymous");
   }

   // with proto or no_bookmark the text is a host name: no password is taken
   for(int k = 0; k < 2; k++) {
      ApiSessionOpenParams p;
      p.url_or_host.set("saved-login");
      p.port.set(other_port);
      if(k == 0)
         p.proto.set("ftp");
      else
         p.no_bookmark = true;
      assert(svc.OpenSession(p, &info).ok());
      CHECK_EQ(S(info.host), "saved-login");
      CHECK_EQ(S(info.user), "");
      assert(!info.has_password);
      assert(svc.CloseSession(info.session_id, true).ok());
   }
   pump_n(other, svc, 50);
   assert(!other.Saw("goodpass"));

   // a slot takes no address: it keeps the port that the password was saved for
   {
      ApiSessionOpenParams p;
      p.url_or_host.set("saved-login");
      p.slot_name.set("saved-slot");
      assert(svc.OpenSession(p, &info).ok());
      assert(svc.CloseSession(info.session_id, true).ok());
      assert(svc.OpenSessionFromSlot("saved-slot", &info).ok());
      CHECK_EQ(S(info.port), home_port);
      assert(info.has_password);
      assert(svc.CloseSession(info.session_id, true).ok());

      // a new location for the slot does not inherit the password
      xstring new_url;
      new_url.setf("ftp://127.0.0.1:%d/pub", other.Port());
      ApiSlotEntry slot;
      assert(svc.SetSlotUrl("saved-slot", new_url, &slot).ok());
      CHECK_EQ(S(slot.port), other_port);
      assert(!slot.has_password);
      CHECK_EQ(slot_password("saved-slot"), "");
      assert(svc.SetSlotUrl("saved-slot", "saved-login", &slot).ok());
      CHECK_EQ(S(slot.port), home_port);
      new_url.setf("ftp://alice@127.0.0.1:%d/pub", other.Port());
      assert(svc.SetSlotUrl("saved-slot", new_url, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(svc.GetSlot("saved-slot", &slot).ok());
      CHECK_EQ(S(slot.port), home_port);
   }

   // a bookmark that names no port stands for the protocol's default port
   static const struct { const char *proto, *port, *padded, *wrong; } defaults[] = {
      {"ftp", "21", "021", "990"},     {"ftps", "990", "0990", "21"}, {"http", "80", "080", "443"},
      {"https", "443", "0443", "80"},  {"hftp", "21", "021", "80"},
   };
   for(size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
      url.setf("%s://alice:goodpass@127.0.0.1/", defaults[i].proto);
      assert(bm.SetBookmark("default-port", url, true).ok());
      expect_port_refusal(open_saved(svc, "default-port", defaults[i].wrong));
      expect_port_refusal(open_saved(svc, "default-port", "2121"));
      const char *const same[] = { 0, defaults[i].port, defaults[i].padded };
      for(int k = 0; k < 3; k++) {
         st = open_saved(svc, "default-port", same[k], 0, 0, false, &info);
         if(st.ok())
            assert(svc.CloseSession(info.session_id, true).ok());
         else
            CHECK_EQ(S(st.field), "proto");   // https in a build without TLS
      }
   }
   // a port written with a leading zero; a service name is no bookmark port here
   assert(bm.SetBookmark("padded-port", "ftp://alice:goodpass@127.0.0.1:021/", true).ok());
   assert(open_saved(svc, "padded-port", "21", 0, 0, false, &info).ok());
   assert(svc.CloseSession(info.session_id, true).ok());
   expect_port_refusal(open_saved(svc, "padded-port", "990"));
   lftp_bookmarks.Add("service-port", "ftp://alice:goodpass@127.0.0.1:ftp/");
   assert(open_saved(svc, "service-port", "21").code == LFTP_API_ERR_INVALID_ARGUMENT);

   // sftp and fish: ssh's configuration decides the port that a URL does not name
   static const char *const ssh[] = {"sftp", "fish"};
   for(size_t i = 0; i < 2; i++) {
      url.setf("%s://alice:goodpass@127.0.0.1/", ssh[i]);
      assert(bm.SetBookmark("ssh-port", url, true).ok());
      expect_port_refusal(open_saved(svc, "ssh-port", "22"));
      url.setf("%s://alice:goodpass@127.0.0.1:2222/", ssh[i]);
      assert(bm.SetBookmark("ssh-port", url, true).ok());
      expect_port_refusal(open_saved(svc, "ssh-port", "22"));
      st = open_saved(svc, "ssh-port", "2222", 0, 0, false, &info);
      if(st.ok())
         assert(svc.CloseSession(info.session_id, true).ok());
      else
         CHECK_EQ(S(st.field), "proto");
   }

   // without a saved password there is nothing to keep
   assert(bm.SetBookmark("no-login", "ftp://127.0.0.1/").ok());
   assert(open_saved(svc, "no-login", "2121", 0, 0, false, &info).ok());
   assert(svc.CloseSession(info.session_id, true).ok());

   static const char *const names[] = {"saved-login", "default-port", "padded-port", "ssh-port", "no-login"};
   for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
      assert(bm.DeleteBookmark(names[i]).ok());
   lftp_bookmarks.Remove("service-port");
   assert(session_count(svc) == 0);
   ConnectionSlot::Cleanup();
   SessionPool::CloseAllNonBlocking();
}

static void expect_too_many(const ApiStatus &st)
{
   if(st.code != LFTP_API_ERR_RATE_LIMITED)
      (void)fprintf(stderr, "expected RATE_LIMITED, got %d \"%s\"\n", static_cast<int>(st.code), S(st.message));
   assert(st.code == LFTP_API_ERR_RATE_LIMITED);
}

static void test_session_limit()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   SessionPool::CloseAllNonBlocking();
   ConnectionSlot::Cleanup();
   live_ftp_settings();
   MockFtpServer srv;
   xstring url;

   // a session in state ERROR counts too
   url.setf("ftp://alice:wrongpass@127.0.0.1:%d/", srv.Port());
   ApiSessionInfo info;
   open_verified(svc, url, &info);
   xstring failed(info.session_id.get());
   wait_state(srv, svc, failed, LFTP_API_SESSION_ERROR, 0);
   assert(open_slot(svc, "ftp://127.0.0.1:2121", "limit-slot", &info).ok());
   xstring second(info.session_id.get());
   FileAccess *pooled = cli_access("ftp", "127.0.0.1", 0, 0);
   const int idx = cli_pool(pooled);
   assert(idx >= 0);
   for(int i = 2; i < 64; i++)
      assert(open_url(svc, "ftp://127.0.0.1:2121").ok());
   assert(session_count(svc) == 64);

   const int connections = srv.accepted;
   url.setf("ftp://alice:goodpass@127.0.0.1:%d/", srv.Port());
   ApiSessionInfo untouched;
   ApiSessionOpenParams p;
   p.url_or_host.set(url);
   p.verify = true;
   p.slot_name.set("limit-new");
   expect_too_many(svc.OpenSession(p, &untouched));
   expect_too_many(svc.OpenSessionFromSlot("limit-slot", &untouched));
   expect_too_many(svc.AdoptCachedSession(idx, &untouched));
   assert(untouched.session_id.get() == 0);
   pump_n(srv, svc, 100);
   assert(srv.accepted == connections);                  // nothing was connected
   assert(ConnectionSlot::FindSession("limit-new") == 0);
   assert(SessionPool::PeekSession(idx) == pooled);      // nor taken out of the pool
   assert(session_count(svc) == 64);                     // nor was a failed one dropped
   assert(svc.GetSession(failed, &info).ok() && info.state == LFTP_API_SESSION_ERROR);
   // a clone for an operation is no session
   {
      FileAccess *clone = 0;
      assert(svc.CloneForOperation(second, &clone).ok());
      SMTaskRef<FileAccess> drop;
      drop = clone;
   }

   // each way works again once a session is closed
   assert(svc.CloseSession(failed, true).ok());
   assert(open_url(svc, "ftp://127.0.0.1:2121", &info).ok());
   expect_too_many(open_url(svc, "ftp://127.0.0.1:2121"));
   assert(svc.CloseSession(info.session_id, true).ok());
   assert(svc.OpenSessionFromSlot("limit-slot", &info).ok());
   expect_too_many(svc.OpenSessionFromSlot("limit-slot", 0));
   assert(svc.CloseSession(info.session_id, true).ok());
   assert(svc.AdoptCachedSession(idx, &info).ok());
   expect_too_many(svc.AdoptCachedSession(idx, 0));
   assert(SessionPool::PeekSession(idx) == 0);
   assert(session_count(svc) == 64);

   ConnectionSlot::Cleanup();
   SessionPool::CloseAllNonBlocking();
}

// Not allowed in the user name of an sftp or fish session.
static const char *const bad_ssh_users[] = {
   "-oProxyCommand=x", "a b",  "a;b",  "a$(b)", "a`b`", "a|b",  "a&b", "a'b",  "a\"b", "a\\b", "a%b",
   "a:b",              "a/b",  "a!b",  "a(b",   "a<b",  "a>b",  "a=b", "a,b",  "~a",   "a#b",  "a*b",
   "a?b",              "a{b}", "a[b]", "a^b",
};

static void expect_bad_user(const ApiStatus &st, const char *user)
{
   if(st.code != LFTP_API_ERR_INVALID_ARGUMENT)
      (void)fprintf(stderr, "user \"%s\" was not refused: %d\n", user, static_cast<int>(st.code));
   assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK_EQ(S(st.field), "user");
}

static void test_ssh_user_names_at_open()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   ConnectionSlot::Cleanup();

   static const char *const good[] = {"bob", "Bob.Smith_1", "bob@example.com", "a+b-c", "j\xc3\xbcrgen", "9"};
   static const char *const ssh[] = {"sftp://127.0.0.1", "fish://127.0.0.1"};
   for(size_t k = 0; k < 2; k++) {
      for(size_t i = 0; i < sizeof(bad_ssh_users) / sizeof(bad_ssh_users[0]); i++)
         expect_bad_user(open_user(svc, ssh[k], bad_ssh_users[i], "pw"), bad_ssh_users[i]);
      assert(session_count(svc) == 0);
      for(size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
         ApiSessionInfo info;
         const ApiStatus st = open_user(svc, ssh[k], good[i], "pw", &info);
         if(st.ok()) {
            CHECK_EQ(S(info.user), good[i]);
            assert(svc.CloseSession(info.session_id, true).ok());
         } else {
            CHECK_EQ(S(st.field), "proto");
         }
      }
   }
   // from a URL, from a bookmark and for a slot: the decoded name counts
   expect_bad_user(open_url(svc, "sftp://a%20b:pw@127.0.0.1/"), "a%20b in a url");
   expect_bad_user(open_url(svc, "fish://a%3Bb:pw@127.0.0.1/"), "a%3Bb in a url");
   lftp_bookmarks.Add("ssh-user", "sftp://a%20b:pw@127.0.0.1/");
   expect_bad_user(open_saved(svc, "ssh-user", 0), "a%20b in a bookmark");
   expect_bad_user(svc.SetSlotUrl("ssh-slot", "sftp://a%20b:pw@127.0.0.1/", 0), "a%20b for a slot");
   expect_bad_user(svc.SetSlotUrl("ssh-slot", "ssh-user", 0), "a bookmark for a slot");
   assert(ConnectionSlot::FindSession("ssh-slot") == 0);
   lftp_bookmarks.Remove("ssh-user");
   assert(session_count(svc) == 0);

   // ftp gives the name to the server only
   ApiSessionInfo info;
   assert(open_user(svc, "ftp://127.0.0.1", "a b;$(c)", "pw", &info).ok());
   assert(svc.CloseSession(info.session_id, true).ok());
}

static void test_ssh_user_names_at_login()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   static const char *const ssh[] = {"sftp://127.0.0.1", "fish://127.0.0.1"};
   for(size_t k = 0; k < 2; k++) {
      ApiSessionInfo info;
      if(!open_user(svc, ssh[k], "bob", "pw", &info).ok())
         continue;   // this build has no such protocol
      for(size_t i = 0; i < sizeof(bad_ssh_users) / sizeof(bad_ssh_users[0]); i++)
         expect_bad_user(login_user(svc, info.session_id, bad_ssh_users[i], "pw"), bad_ssh_users[i]);
      assert(svc.GetSession(info.session_id, &info).ok());
      CHECK_EQ(S(info.user), "bob");
      assert(login_user(svc, info.session_id, "j\xc3\xbcrgen@host+1", "pw").ok());
      assert(svc.CloseSession(info.session_id, true).ok());
   }
}

// A slot or cached connection that the command line made is held to the same names.
static void test_ssh_user_names_of_foreign_entries()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   SessionPool::CloseAllNonBlocking();
   ConnectionSlot::Cleanup();
   static const char *const schemes[] = {"sftp", "fish"};
   static const char *const users[] = {"a b", "a;b", "a$(b)", ""};
   for(size_t k = 0; k < 2; k++) {
      FileAccess *probe = FileAccess::New(schemes[k], "127.0.0.1", 0);
      if(!probe)
         continue;   // this build has no such protocol
      SMTask::Delete(probe);
      for(size_t i = 0; i < sizeof(users) / sizeof(users[0]); i++) {
         cli_set_slot("cli-ssh-user", cli_access(schemes[k], "127.0.0.1", users[i], "pw"));
         FileAccess *pooled = cli_access(schemes[k], "127.0.0.1", users[i], "poolpw");
         const int idx = cli_pool(pooled);
         assert(idx >= 0);
         expect_bad_user(svc.OpenSessionFromSlot("cli-ssh-user", 0), users[i]);
         expect_bad_user(svc.AdoptCachedSession(idx, 0), users[i]);
         assert(SessionPool::PeekSession(idx) == pooled);
         assert(session_count(svc) == 0);
         SessionPool::CloseAllNonBlocking();
         ConnectionSlot::Cleanup();
      }
   }
}

// `len` bytes: `start`, then 'a's.
static const char *text_of(xstring &s, const char *start, size_t len)
{
   s.set(start);
   while(s.length() < len)
      s.append('a');
   return s.get();
}

static void expect_too_long(const ApiStatus &st, const char *field)
{
   if(st.code != LFTP_API_ERR_INVALID_ARGUMENT || strcmp(S(st.field), field) != 0)
      (void)fprintf(stderr, "a long %s was not refused: %d \"%s\"\n", field, static_cast<int>(st.code), S(st.message));
   assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK_EQ(S(st.field), field);
}

static void test_long_open_strings()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   ConnectionSlot::Cleanup();
   xstring longer;
   static const char *const fields[] = {"url_or_host", "proto", "port", "user", "password", "slot_name"};
   for(size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
      const char *value = text_of(longer, "", 4097);
      ApiSessionOpenParams p;
      p.url_or_host.set(i == 0 ? value : "127.0.0.1");
      p.proto.set(i == 1 ? value : "ftp");
      p.port.set(i == 2 ? value : 0);
      p.user.set(i == 3 ? value : "u");
      p.password.set(i == 4 ? value : "pw");
      p.has_password = true;
      p.slot_name.set(i == 5 ? value : 0);
      expect_too_long(svc.OpenSession(p, 0), fields[i]);
   }
   assert(session_count(svc) == 0);
   // 4096 bytes are not too many
   ApiSessionInfo info;
   assert(open_user(svc, "ftp://127.0.0.1", text_of(longer, "u", 4096), "pw", &info).ok());
   assert(svc.CloseSession(info.session_id, true).ok());
   assert(open_user(svc, "ftp://127.0.0.1", "u", text_of(longer, "p", 4096), &info).ok());
   assert(svc.CloseSession(info.session_id, true).ok());
   assert(open_url(svc, text_of(longer, "ftp://127.0.0.1/", 4096), &info).ok());
   assert(svc.CloseSession(info.session_id, true).ok());
}

static void test_long_session_strings()
{
   Sandbox sb;
   ApiPolicy policy;
   assert(policy.AddAllowedLocalDir(sb.root).ok());
   policy.Seal();
   BookmarkAliasCacheService bm(policy);
   SessionSlotService svc(policy, bm);
   ConnectionSlot::Cleanup();
   ApiSessionInfo info;
   assert(open_user(svc, "ftp://127.0.0.1", "u", "pw", &info).ok());
   xstring id(info.session_id.get());
   xstring longer;
   text_of(longer, "s", 4097);

   expect_too_long(svc.GetSession(longer, 0), "session_id");
   expect_too_long(login_user(svc, longer, "v", "pw"), "session_id");
   expect_too_long(svc.AnonymousLoginSession(longer, false, 0), "session_id");
   expect_too_long(svc.ChangeRemoteDir(longer, "x", false, 0), "session_id");
   expect_too_long(svc.SetLocalDir(longer, ".", 0), "session_id");
   expect_too_long(svc.DisconnectIdleSession(longer, false), "session_id");
   expect_too_long(svc.DisconnectIdleSession(longer, true), "session_id");
   expect_too_long(svc.CloseSession(longer, true), "session_id");
   expect_too_long(svc.AssignSlotFromSession("long-slot", longer, 0), "session_id");

   expect_too_long(login_user(svc, id, longer, "pw"), "user");
   expect_too_long(login_user(svc, id, "v", longer), "password");
   expect_too_long(svc.ChangeRemoteDir(id, longer, false, 0), "remote_path");
   expect_too_long(svc.SetLocalDir(id, longer, 0), "local_path");
   assert(svc.GetSession(id, &info).ok());
   CHECK_EQ(S(info.user), "u");
   CHECK_EQ(S(info.remote_cwd), "~");
   assert(session_count(svc) == 1);

   expect_too_long(svc.GetSlot(longer, 0), "slot_name");
   expect_too_long(svc.AssignSlotFromSession(longer, id, 0), "slot_name");
   expect_too_long(svc.OpenSessionFromSlot(longer, 0), "slot_name");
   expect_too_long(svc.DeleteSlot(longer), "slot_name");
   expect_too_long(svc.SetSlotUrl(longer, "ftp://127.0.0.1/", 0), "slot_name");
   assert(svc.SetSlotUrl("long-slot", "ftp://127.0.0.1:2121/kept", 0).ok());
   expect_too_long(svc.SetSlotUrl("long-slot", text_of(longer, "ftp://127.0.0.1/", 4097), 0), "url");
   ApiSlotEntry slot;
   assert(svc.GetSlot("long-slot", &slot).ok());
   CHECK_EQ(S(slot.port), "2121");
   assert(svc.SetSlotUrl("long-slot", text_of(longer, "ftp://127.0.0.1/", 4096), 0).ok());

   // a path that is longer only by joining is not refused
   assert(svc.ChangeRemoteDir(id, text_of(longer, "d", 4096), false, &info).ok());
   assert(svc.ChangeRemoteDir(id, "more", false, &info).ok());
   assert(strlen(S(info.remote_cwd)) > 4096);

   assert(svc.CloseSession(id, true).ok());
   ConnectionSlot::Cleanup();
}

int main(int argc, char **argv)
{
   private_home(argv);
   static char fallback_prog[] = "api-sessions";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   FileAccess::ClassInit();
   // Never touch ~/.local/share/lftp/bookmarks from unit tests.
   assert(ResMgr::Set("bmk:auto-sync", 0, "no") == 0);

   test_no_folder_until_one_is_added();
   test_file_session_and_lcd_confinement();
   test_protocol_auth_netrc_bookmark_and_redaction_guards();
   test_literal_credentials_and_login_arguments();
   test_file_session_cd_and_login();
   test_loopback_mock_ftp_live_verification();
   test_slots_and_scache_lifecycle();
   test_foreign_slots_and_cache_entries_are_rechecked();
   test_slot_propagation_per_protocol();
   test_slot_binding_follows_live_verification();
   test_cd_refuses_url_forms_without_expanding_them();
   test_protocol_substitution_respects_allowlist();
   test_remote_cwd_redaction_and_plain_paths();
   test_borrow_refuses_an_object_left_open();
   test_http_cwd_url_after_login();
   test_slot_changes_never_feed_the_connection_cache();
   test_ctx_destroy_drains_garbage_of_a_connected_session();
   test_clone_for_operation();
   test_clone_for_operation_protocol_policy();
   test_cache_credentials_end_with_the_session();
   test_foreign_entries_with_option_like_user();
   test_cached_listing_error_keeps_its_code();
   test_redact_for_session();
   test_saved_password_stays();
   test_session_limit();
   test_ssh_user_names_at_open();
   test_ssh_user_names_at_login();
   test_ssh_user_names_of_foreign_entries();
   test_long_open_strings();
   test_long_session_strings();
   ConnectionSlot::Cleanup();
   SessionPool::CloseAllNonBlocking();

   SMTask::CollectGarbage();
   return 0;
}
