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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/BookmarkAliasCacheService.h"
#include "api/SessionSlotService.h"
#include "FileAccess.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "bookmark.h"

char *program_name;

using namespace lftp_api;

static const char *S(const xstring_c &s)
{
   return s.get() ? s.get() : "";
}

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
   assert(!strcmp(S(info.user), ""));
   assert(!info.has_password);
   assert(!strcmp(S(info.remote_cwd), "~"));
   assert(!strcmp(S(info.connect_url), "ftp://127.0.0.1:2121"));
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
   assert(!strcmp(S(info.remote_cwd), "~/pub"));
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
      p.password.set("p%0d%0aw");
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
      p.password.set("pw");
      p.user.set("a%00b");
      assert(svc.OpenSession(p, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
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
   assert(!strcmp(S(info.user), "alice"));
   assert(info.has_password);
   assert(!strcmp(S(info.remote_cwd), "~/pub"));
   assert(!strcmp(S(info.connect_url), "ftp://alice:***@127.0.0.1:2121/pub"));
   assert(!info_contains(info, "topsecret"));
   const char *pw_id = info.session_id.get();
   ApiSessionInfo again;
   assert(svc.GetSession(pw_id, &again).ok());
   assert(!info_contains(again, "topsecret"));
   assert(!strcmp(S(again.connect_url), "ftp://alice:***@127.0.0.1:2121/pub"));

   assert(open_url(svc, "ftp://alice:topsecret@127.0.0.1:2121/%2Fpub", &info).ok());
   assert(!strcmp(S(info.remote_cwd), "/pub"));
   assert(!strcmp(S(info.connect_url), "ftp://alice:***@127.0.0.1:2121/%2Fpub"));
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
   assert(!strcmp(S(info.remote_cwd), "/app/"));
   assert(!strcmp(S(info.connect_url), "http://u:***@127.0.0.1:8080/app/"));
   FileAccess *hfa = 0;
   assert(svc.BorrowSessionFileAccess(info.session_id, &hfa).ok());
   assert(!hfa->GetCwd().is_file);
   assert(hfa->GetCwd().url && !strstr(hfa->GetCwd().url, "pw") && !strstr(hfa->GetCwd().url, "u:"));
   assert(open_url(svc, "http://127.0.0.1:8080/app/dir/file", &info).ok());
   assert(!strcmp(S(info.remote_cwd), "/app/dir/file"));
   assert(svc.BorrowSessionFileAccess(info.session_id, &hfa).ok());
   assert(hfa->GetCwd().is_file);
   assert(!strcmp(S(info.connect_url), "http://127.0.0.1:8080/app/dir/file"));
   assert(open_url(svc, "http://127.0.0.1:8080", &info).ok());
   assert(!strcmp(S(info.remote_cwd), "/"));

   // bookmarks
   assert(bm.SetBookmark("mirror1", "ftp://alice:s3cr3t@127.0.0.1:2121/pub", true).ok());
   assert(open_url(svc, "mirror1", &info).ok());
   assert(!strcmp(S(info.proto), "ftp"));
   assert(!strcmp(S(info.host), "127.0.0.1"));
   assert(!strcmp(S(info.user), "alice"));
   assert(info.has_password);
   assert(!strcmp(S(info.remote_cwd), "~/pub"));
   assert(!info_contains(info, "s3cr3t"));
   {
      ApiSessionOpenParams p;
      p.url_or_host.set("mirror1");
      p.no_bookmark = true;   // "mirror1" is now a host name
      assert(svc.OpenSession(p, &info).ok());
      assert(!strcmp(S(info.host), "mirror1"));
      assert(!strcmp(S(info.user), ""));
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
      assert(!strcmp(S(info.remote_cwd), "~/x"));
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

   // slot binding is reserved for the slot dispatch
   {
      ApiSessionOpenParams p;
      p.url_or_host.set("ftp://127.0.0.1");
      p.slot_name.set("prod");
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

int main(int argc, char **argv)
{
   static char fallback_prog[] = "api-sessions";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   FileAccess::ClassInit();
   // Never touch ~/.local/share/lftp/bookmarks from unit tests.
   assert(ResMgr::Set("bmk:auto-sync", 0, "no") == 0);

   test_file_session_and_lcd_confinement();
   test_protocol_auth_netrc_bookmark_and_redaction_guards();

   SMTask::CollectGarbage();
   return 0;
}
