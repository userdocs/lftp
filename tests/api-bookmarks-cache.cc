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
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>
#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/BookmarkAliasCacheService.h"
#include "api/SessionSlotService.h"
#include "FileAccess.h"
#include "LsCache.h"
#include "History.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "alias.h"
#include "bookmark.h"
#include "url.h"

char *program_name;

using namespace lftp_api;

static const ApiBookmarkEntry *find_bm(const xarray_p<ApiBookmarkEntry> &v, const char *name)
{
   for(int i = 0; i < v.count(); i++)
      if(!strcmp(v[i]->name, name))
         return v[i];
   return 0;
}

static const ApiAliasEntry *find_alias(const xarray_p<ApiAliasEntry> &v, const char *name)
{
   for(int i = 0; i < v.count(); i++)
      if(!strcmp(v[i]->name, name))
         return v[i];
   return 0;
}

// Result arrays live in function-local statics: clang-analyzer's VirtualCall
// check reports a false positive on xarray_p's destructor (it calls the virtual
// dispose() by design) whenever a populated local xarray_p is destroyed.
static xarray_p<ApiBookmarkEntry> &scratch_bm_list()
{
   static xarray_p<ApiBookmarkEntry> list;
   list.truncate();
   return list;
}

static xarray_p<ApiAliasEntry> &scratch_alias_list()
{
   static xarray_p<ApiAliasEntry> list;
   list.truncate();
   return list;
}

static void test_bookmark_crud_and_password_hygiene()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   assert(svc.SetBookmark("mirror1", "ftp://alice:s3cr3t@127.0.0.1:2121/pub", false).ok());
   xstring_c raw;
   assert(svc.LookupValidatedBookmarkRawUrl("mirror1", &raw).ok());
   assert(!strcmp(raw, "ftp://alice@127.0.0.1:2121/pub"));

   assert(svc.SetBookmark("mirror2", "ftp://alice:s3cr3t@127.0.0.1:2121/pub", true).ok());
   assert(svc.LookupValidatedBookmarkRawUrl("mirror2", &raw).ok());
   assert(!strcmp(raw, "ftp://alice:s3cr3t@127.0.0.1:2121/pub"));

   ApiBookmarkEntry e;
   assert(svc.GetBookmark("mirror2", &e).ok());
   assert(!strcmp(e.name, "mirror2"));
   assert(!strcmp(e.url, "ftp://alice:***@127.0.0.1:2121/pub"));

   xarray_p<ApiBookmarkEntry> &list = scratch_bm_list();
   assert(svc.ListBookmarks(list).ok());
   const ApiBookmarkEntry *l2 = find_bm(list, "mirror2");
   assert(l2 && !strcmp(l2->url, "ftp://alice:***@127.0.0.1:2121/pub"));
   const ApiBookmarkEntry *l1 = find_bm(list, "mirror1");
   assert(l1 && !strcmp(l1->url, "ftp://alice@127.0.0.1:2121/pub"));

   // bmk:save-passwords (registered by commands.cc, absent in a library-only link)
   // keeps the password without the explicit flag.
   if(ResMgr::Set("bmk:save-passwords", "keep.example.com", "yes") == 0) {
      assert(svc.SetBookmark("kept", "ftp://u:pw@keep.example.com/x", false).ok());
      assert(svc.LookupValidatedBookmarkRawUrl("kept", &raw).ok());
      assert(strstr(raw, ":pw@") != 0);
      assert(svc.DeleteBookmark("kept").ok());
      ResMgr::Set("bmk:save-passwords", "keep.example.com", (const char *)0);
   }

   assert(svc.DeleteBookmark("mirror1").ok());
   assert(svc.DeleteBookmark("mirror1").code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.GetBookmark("mirror1", &e).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.LookupValidatedBookmarkRawUrl("mirror1", &raw).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.DeleteBookmark("mirror2").ok());
}

static void test_bookmark_injection_recursion_and_confinement_guards()
{
   char tmpl[] = "/tmp/lftp-api-bm-XXXXXX";
   char *dir = mkdtemp(tmpl);
   assert(dir != 0);
   char *canon_dir = realpath(dir, 0);
   assert(canon_dir != 0);

   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(canon_dir).ok());
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   const char *bad_names[] = { "a b", "a\tb", "a\rb", "a\nb", "a://b", "", "q\"x", "q'x", "q\\x" };
   for(size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++)
      assert(svc.SetBookmark(bad_names[i], "ftp://host/dir").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetBookmark(0, "ftp://host/dir").code == LFTP_API_ERR_INVALID_ARGUMENT);

   const char *bad_urls[] = {
      "ftp://h/a\rb", "ftp://h/a\nb", "ftp://h/a b", "ftp://h/a\tb", "ftp://h/a%00b", "ftp://h/a%00",
      "ftp://h/a;b", "ftp://h/a|b", "ftp://h/a&b", "ftp://h/a`b", "ftp://h/a$b", "ftp://h/a>b", "ftp://h/a<b",
      "host/dir", "ftp:///nohost", "", "ftp://h/\x01", "ftp://h/a\"b", "ftp://h/a'b", "ftp://h/a\\b",
      "ftp://h/a%01b", "ftp://h/a%1fb", "ftp://h/a%7Fb", "ftp://h/a%0ab", "ftp://a:pa/SECRET@h/x", "ftp://h:abc/x"
   };
   for(size_t i = 0; i < sizeof(bad_urls) / sizeof(bad_urls[0]); i++)
      assert(svc.SetBookmark("good", bad_urls[i]).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetBookmark("good", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

   assert(svc.SetBookmark("m", "bm:mirror2").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetBookmark("m", "slot:main").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetBookmark("m", "gopher://host").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetBookmark("m", "../../tmp/evil://host").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetBookmark("m", "ev.il://host").code == LFTP_API_ERR_POLICY_DENIED);

   assert(svc.SetBookmark("m", "file:///etc").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetBookmark("m", "file://remotehost/tmp").code == LFTP_API_ERR_INVALID_ARGUMENT);
   xstring inside;
   inside.setf("file://%s/sub", canon_dir);
   assert(svc.SetBookmark("inside", inside).ok());
   xstring_c raw;
   assert(svc.LookupValidatedBookmarkRawUrl("inside", &raw).ok());
   assert(!strcmp(raw, inside));
   assert(svc.DeleteBookmark("inside").ok());

   // Legacy tainted / recursive entries seeded directly
   lftp_bookmarks.Add("tainted", "ftp://host/dir; !id");
   lftp_bookmarks.Add("loop", "bm:loop");
   lftp_bookmarks.Add("slotbm", "slot:main");
   lftp_bookmarks.Add("schemeless", "bm:secret@host");
   lftp_bookmarks.Add("spacepw", "ftp://u:pa ss@host/");
   assert(svc.LookupValidatedBookmarkRawUrl("tainted", &raw).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.LookupValidatedBookmarkRawUrl("loop", &raw).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.LookupValidatedBookmarkRawUrl("slotbm", &raw).code == LFTP_API_ERR_POLICY_DENIED);

   xarray_p<ApiBookmarkEntry> &list = scratch_bm_list();
   assert(svc.ListBookmarks(list).ok());
   const ApiBookmarkEntry *e = find_bm(list, "schemeless");
   assert(e && !strcmp(e->url, "***"));
   e = find_bm(list, "loop");
   assert(e && !strcmp(e->url, "***"));
   e = find_bm(list, "tainted");
   assert(e && !strcmp(e->url, "***"));
   e = find_bm(list, "spacepw");
   assert(e && !strstr(e->url, "ss@") && !strstr(e->url, "pa "));

   ApiBookmarkEntry one;
   assert(svc.GetBookmark("schemeless", &one).ok());
   assert(!strstr(one.url, "secret"));
   assert(svc.GetBookmark("loop", &one).ok());
   assert(!strcmp(one.url, "***"));

   // Error text must never echo URLs or passwords
   ApiStatus st = svc.SetBookmark("m", "ftp://alice:topsecret@h/a;b");
   assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(!strstr(st.message, "topsecret") && (!st.field || !strstr(st.field, "topsecret")));

   const char *cleanup[] = { "tainted", "loop", "slotbm", "schemeless", "spacepw" };
   for(size_t i = 0; i < sizeof(cleanup) / sizeof(cleanup[0]); i++)
      lftp_bookmarks.Remove(cleanup[i]);

   free(canon_dir);
   rmdir(dir);
}

// Seed values directly (bypassing SetAlias), then verify both GetAlias and
// ListAliases produce `expected` and never contain `secret`.
struct AliasCase {
   const char *value;
   const char *expected;
   const char *secret;
   const char *pre_name;    // alias defined while the case runs (first-word-is-alias)
   const char *pre_value;
};

static void test_alias_redaction()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   static const AliasCase cases[] = {
   { "open -u alice,pw host", "open -u alice,*** ***", "pw", 0, 0 },
   { "open -ualice,pw host", "open -ualice,*** ***", "pw", 0, 0 },
   { "open -u alice:pw host", "open -u alice:*** ***", "pw", 0, 0 },
   { "open -u alice host", "open -u alice host", 0, 0, 0 },
   { "open --user alice --password pw host", "open --user alice --password *** ***", "pw", 0, 0 },
   { "open --user=alice,pw host", "open --user=alice,*** ***", "pw", 0, 0 },
   { "open --password=pw host", "open --password=*** ***", "pw", 0, 0 },
   { "open -u alice,pw", "open -u alice,***", "pw", 0, 0 },
   { "open -u", "***", 0, 0, 0 },
   { "open -u ftp://a:pw@h host", "open -u *** ***", "pw", 0, 0 },
   { "open bob:pw@host", "open bob:***@host", "pw", 0, 0 },
   { "open bob:p@w:x@host", "open bob:***@host", "p@w", 0, 0 },
   { "open bob:p@w:x@host", "open bob:***@host", "x@", 0, 0 },
   { "open bm:secret@host", "open bm:***@host", "secret", 0, 0 },
   { "user alice pw", "user alice ***", "pw", 0, 0 },
   { "login alice pw", "login alice ***", "pw", 0, 0 },
   { "quote PASS pw", "***", "pw", 0, 0 },
   { "site chmod 600 pw", "***", "pw", 0, 0 },
   { "bookmark add x ftp://u:pw@h/", "***", "pw", 0, 0 },
   { "lftp -u alice,pw host", "***", "pw", 0, 0 },
   { "mirror --on-change=x ftp://u:pw@h/ b", "***", "pw", 0, 0 },
   { "mirror ftp://u:pw@h/a b", "mirror ftp://u:***@h/a b", "pw", 0, 0 },
   { "lcd /tmp", "lcd /tmp", 0, 0, 0 },
   { "set ftp:proxy u:SEC RET@h:1", "***", "SEC", 0, 0 },
   { "set http:proxy http://u:123 45@p:1", "***", "123", 0, 0 },
   { "set sftp:connect-program open -u alice,pw host", "set sftp:connect-program *** *** *** ***", "pw", 0, 0 },
   { "open bob:SEC RET@host", "***", "SEC", 0, 0 },
   { "open ftp://u:123 45@host", "***", "123", 0, 0 },
   { "o -u alice,pw host", "***", "pw", 0, 0 },
   { "open -du alice,pw host", "***", "pw", 0, 0 },
   { "open -u \"alice,p w\" host", "***", "p w", 0, 0 },
   { "open -e 'x' host", "***", 0, 0, 0 },
   { "set ftp:anon-pass pw", "set ftp:anon-pass ***", "pw", 0, 0 },
   { "set ftp:anon-pass/host pw", "set ftp:anon-pass/host ***", "pw", 0, 0 },
   { "set nosuch:var pw", "set nosuch:var ***", "pw", 0, 0 },
   { "set -d ftp:anon-pass pw", "***", "pw", 0, 0 },
   { "set http:proxy http://u:pw@p:1", "set http:proxy http://u:***@p:1", "pw", 0, 0 },
   { "set ftp:proxy u:pw@p:1", "set ftp:proxy u:***@p:1", "pw", 0, 0 },
   { "set ftp:passive-mode on", "set ftp:passive-mode on", 0, 0, 0 },
   { "open ftp://u:p w@host", "***", "p w", 0, 0 },
   { "open ftp://u:pw@host/x", "open ftp://u:***@host/x", "pw", 0, 0 },
   { "open x:y ftp://u:pw@host/x", "***", "pw", 0, 0 },
   { "get x:ftp://u:pw@host/x", "get ***", "pw", 0, 0 },
   { "get ftp://[::1]:21/x", "get ftp://[::1]:21/x", 0, 0, 0 },
   { "get ftp://[fe80::1%eth0]/a@b", "get ftp://[fe80::1%eth0]/a@b", 0, 0, 0 },
   // a '[' that does not start an address does not excuse a password
   { "get ftp://[u:pa ss@h/x", "***", "pa", 0, 0 },
   { "get ftp://host:21/x", "get ftp://host:21/x", 0, 0, 0 },
   { "open 'ftp://u:pw@h'", "***", "pw", 0, 0 },
   { "open ftp://u:pw@h # c", "***", "pw", 0, 0 },
   { "open ftp://u:pw@h\\ x", "***", "pw", 0, 0 },
   { "open ftp://u:pw@h; !id", "***", "pw", 0, 0 },
   { "shell echo pw", "***", "pw", 0, 0 },
   { "command open -u a,pw h", "***", "pw", 0, 0 },
   { "queue open -u a,pw h", "***", "pw", 0, 0 },
   { "mystery -u a,pw h", "***", "pw", 0, 0 },
   { "basealias x pw", "***", "pw", "basealias", "open -u a,pw host" },
   { "cls -la", "***", 0, "cls", "something" },
   { "cls -la", "cls -la", 0, 0, 0 },
   { "open -p 2121 host", "open -p 2121 host", 0, 0, 0 },
   { "open alice@host:21", "open alice@host:21", 0, 0, 0 },
   { "open  -p  2121   host", "open  -p  2121   host", 0, 0, 0 },
   // a password split by a space (core drops the quotes of the alias value)
   { "get ftp://u:12 34@h/x", "***", "34", 0, 0 },
   { "open ftp://u:12 34@h/x", "***", "34", 0, 0 },
   { "get ftp://u: pw@h/x", "***", "pw", 0, 0 },
   { "open ftp://u: pw@h/x", "***", "pw", 0, 0 },
   { "get ftp://bob@corp.com:s3 cret@h/x", "***", "cret", 0, 0 },
   { "open ftp://bob@corp.com:s3 cret@h/x", "***", "cret", 0, 0 },
   { "get ftp://u:p@w x@h/y", "***", "w x", 0, 0 },
   { "open ftp://u:p@w x@h/y", "***", "w x", 0, 0 },
   // open takes one site: more than one positional argument is not understood
   { "open -u alice,pa ss host", "***", "ss", 0, 0 },
   { "connect -u alice,pa ss host", "***", "ss", 0, 0 },
   { "open -p 21 host other", "***", "other", 0, 0 },
   // a tab or several spaces split the password too
   { "get ftp://u:12\t34@h/x", "***", "34", 0, 0 },
   { "get ftp://u:1 2 3@h/x", "***", "2 3", 0, 0 },
   // -u "user with space,password": the positional argument holds the password
   { "open -u my user,pw", "***", "pw", 0, 0 },
   { "open -u my user:pw", "***", "pw", 0, 0 },
   { "open -umy user:pw", "***", "pw", 0, 0 },
   { "open -u my user:12", "***", "12", 0, 0 },
   { "open -u alice ftp://host/x", "***", "host", 0, 0 },   // could be "alice ftp://host/x"
   { "open -u alice,pa ss://wd!", "***", "ss", 0, 0 },
   { "open --password pa !^ss://wd%", "***", "ss", 0, 0 },
   { "open -u my user://pw!", "***", "pw", 0, 0 },
   { "open -u alice,pa ]12:34:]", "***", "34", 0, 0 },
   { "open -u alice,pa [a::%12]", "***", "12", 0, 0 },
   { "open --password pa -p ss!", "***", "ss", 0, 0 },
   { "open --password pa --port=ss!", "***", "ss", 0, 0 },
   { "open --password pa --slot=ss!", "***", "ss", 0, 0 },
   { "open -u alice,pa -uss!", "***", "ss", 0, 0 },
   { "open --password=pa --password=ss h", "***", "ss", 0, 0 },
   { "open --password pa -u ss!", "***", "ss", 0, 0 },
   { "open --password pa -uss!", "***", "ss", 0, 0 },
   { "open --password pa --user=ss!", "***", "ss", 0, 0 },
   { "open -u alice,pw -p 21 -s one ftp.example.com", "open -u alice,*** -p 21 -s *** ftp.example.com", "pw", 0, 0 },
   { "open --user=my user:pw", "***", "pw", 0, 0 },
   { "open -u alice S3cret^", "***", "S3cret", 0, 0 },
   { "open -u alice,pa ss:wd", "***", "ss", 0, 0 },
   { "open -u alice,pa ss/w%d", "***", "ss", 0, 0 },
   { "open --password pa ss:wd", "***", "ss", 0, 0 },
   { "open --password=pa =ss", "***", "ss", 0, 0 },
   { "open -u alice,pa h:12x", "***", "12x", 0, 0 },
   { "open -u alice,pw bob@h.example:21/pub/x-1", "open -u alice,*** ***@h.example:21/pub/x-1", "pw", 0, 0 },
   { "open -u alice,pw [::1]:21", "open -u alice,*** [::1]:21", "pw", 0, 0 },
   { "connect -u my user,pw", "***", "pw", 0, 0 },
   // a password split by a space, with the site left to the caller of the alias:
   // the rest of the password is not told from a site, and is masked
   { "open -u alice,pa ss", "open -u alice,*** ***", "ss", 0, 0 },
   { "open -ualice,pa ss", "open -ualice,*** ***", "ss", 0, 0 },
   { "open --user=alice,pa ss", "open --user=alice,*** ***", "ss", 0, 0 },
   { "open --password pa qq", "open --password *** ***", "qq", 0, 0 },
   { "open --password=pa qq", "open --password=*** ***", "qq", 0, 0 },
   { "open -u alice,pa s@s", "open -u alice,*** ***", "s@s", 0, 0 },
   { "open -u alice,pa [12:34:]", "open -u alice,*** ***", "34", 0, 0 },
   { "open -u alice,pa ss:12", "open -u alice,*** ***", "ss", 0, 0 },
   { "open --password pa -p ss", "***", "ss", 0, 0 },
   { "open --password pa -s qq", "open --password *** -s ***", "qq", 0, 0 },
   { "open --password pa --slot=qq", "open --password *** --slot=***", "qq", 0, 0 },
   // sites which are clearly no rest of a password stay readable
   { "open -u alice,pw ftp.example.com", "open -u alice,*** ftp.example.com", "pw", 0, 0 },
   { "open --password pw localhost:21/pub", "open --password *** localhost:21/pub", "pw", 0, 0 },
   { "open -u alice ftp.example.com", "open -u alice ftp.example.com", 0, 0, 0 },
   { "open -u alice,pw 192.0.2.7:2121", "open -u alice,*** 192.0.2.7:2121", "pw", 0, 0 },
   { "open -u alice,pw FTP.Example.COM.", "open -u alice,*** FTP.Example.COM.", "pw", 0, 0 },
   // of a word with '@' at most what follows the last one is shown
   { "open -u alice,pa qq@wd.example", "open -u alice,*** ***@wd.example", "qq", 0, 0 },
   { "open --password pa qq@wd.example:21/pub", "open --password *** ***@wd.example:21/pub", "qq", 0, 0 },
   { "open -u alice,pa qq@wd", "open -u alice,*** ***", "qq", 0, 0 },
   { "open -u alice,pa qq@zz@wd.example", "***", "qq", 0, 0 },
   // what is no valid host name or address
   { "open --password pa 1.2", "open --password *** ***", "1.2", 0, 0 },
   { "open -u alice,pa qq.12", "open -u alice,*** ***", "qq", 0, 0 },
   { "open -u alice,pa qq..wd", "open -u alice,*** ***", "qq", 0, 0 },
   { "open -u alice,pa qq.", "open -u alice,*** ***", "qq", 0, 0 },
   { "open -u alice,pa .qq", "open -u alice,*** ***", "qq", 0, 0 },
   // a single dotted word reads as a host name
   { "open -u alice,pa qq.wd", "open -u alice,*** qq.wd", 0, 0, 0 },
   // several words: nothing of any of them
   { "open -u alice,pa qq.wd ftp.example.com", "***", "qq", 0, 0 },
   { "open -p 21 -u alice,pa qq.wd ftp.example.com", "***", "qq", 0, 0 },
   { "open -u alice,pa -p 21 qq.wd ftp.example.com", "***", "qq", 0, 0 },
   { "open ftp.example.com -u alice,pa qq", "***", "qq", 0, 0 },
   { "open ftp.example.com -u alice,pw", "open ftp.example.com -u alice,***", "pw", 0, 0 },
   { "open -u alice,pw ftp.example.com && cls", "***", "pw", 0, 0 },
   { "cls; open -u alice,pw ftp.example.com", "***", "pw", 0, 0 },
   // a URL with such a host stays readable, its own login masked as usual
   { "open -u alice,pw ftp://ftp.example.com/pub", "open -u alice,*** ftp://ftp.example.com/pub", "pw", 0, 0 },
   { "open --password pw sftp://bob:other@[::1]:22/", "open --password *** sftp://***@[::1]:22/", "other", 0, 0 },
   // a user name after a password is not shown, nor a path or query which is not
   // in plain characters
   { "open -u alice,pa ftp://qq@wd.example/", "open -u alice,*** ftp://***@wd.example/", "qq", 0, 0 },
   { "open -u alice,pa http://qq:zz@wd.example:8/~a/x-1", "open -u alice,*** http://***@wd.example:8/~a/x-1", "qq", 0, 0 },
   { "open -u alice,pw http://h.example/x?key=qq", "open -u alice,*** http://h.example/***", "qq", 0, 0 },
   { "open -u alice,pw http://h.example/a=qq", "open -u alice,*** http://h.example/***", "qq", 0, 0 },
   { "open -u alice,pw sftp://qq@[::1]:22/x%qq", "open -u alice,*** sftp://***@[::1]:22/***", "qq", 0, 0 },
   { "open -u alice,pw ftp://h.example", "open -u alice,*** ftp://h.example", "pw", 0, 0 },
   // after an empty password the next word is the password, however it reads
   { "open -u alice, S3.cret", "open -u alice,*** ***", "S3", 0, 0 },
   { "open -ualice, S3.cret", "open -ualice,*** ***", "S3", 0, 0 },
   { "open --user=alice: S3.cret", "open --user=alice:*** ***", "S3", 0, 0 },
   { "open --user alice: S3.cret", "open --user alice:*** ***", "S3", 0, 0 },
   { "open --password= S3.cret", "open --password=*** ***", "S3", 0, 0 },
   { "open -u alice, -B S3.cret", "open -u alice,*** -B ***", "S3", 0, 0 },
   { "open --password= ftp://S3.cret/", "open --password=*** ***", "S3", 0, 0 },
   { "open -u alice,pa qq://wd.example/", "***", "qq", 0, 0 },
   { "open -u alice,pa ftp://qq", "***", "qq", 0, 0 },
   { "open -u alice,pa qq@ftp://wd.example/", "***", "qq", 0, 0 },
   { "open -u alice,pa ftp://wd.example/x@qq", "***", "qq", 0, 0 },
   { "open -u alice,pa ftp://qq:12/wd@h.example", "***", "qq", 0, 0 },
   // the closure of a setting name
   { "set net:limit-rate/u:pw@h 5", "set net:limit-rate/u:***@h 5", "pw", 0, 0 },
   { "set net:limit-rate/ftp://u:pw@h 5", "set net:limit-rate/ftp://u:***@h 5", "pw", 0, 0 },
   { "set net:limit-rate/u:12 34@h", "***", "34", 0, 0 },
   { "set net:limit-rate/u: pw@h 5", "***", "pw", 0, 0 },
   { "set net:limit-rate/ftp.example.com 5", "set net:limit-rate/ftp.example.com 5", 0, 0, 0 },
   // a name that is no setting
   { "set u:pw@h 5", "set *** ***", "pw", 0, 0 },
   { "set ftp://u:pw@h/x", "set ***", "pw", 0, 0 },
   { "set u:12 34@h", "***", "34", 0, 0 },
   };

   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      const AliasCase &c = cases[i];
      if(c.pre_name)
         Alias::Add(c.pre_name, c.pre_value);
      Alias::Add("tstalias", c.value);

      ApiAliasEntry e;
      assert(svc.GetAlias("tstalias", &e).ok());
      if(strcmp(e.value, c.expected) != 0) {
         (void)fprintf(stderr, "alias redaction mismatch\n  value:    %s\n  expected: %s\n  got:      %s\n",
                       c.value, c.expected, e.value.get());
         abort();
      }
      if(c.secret)
         assert(!strstr(e.value, c.secret));

      xarray_p<ApiAliasEntry> &list = scratch_alias_list();
      assert(svc.ListAliases(list).ok());
      const ApiAliasEntry *l = find_alias(list, "tstalias");
      assert(l != 0);
      assert(strcmp(l->value, c.expected) == 0);
      if(c.secret)
         assert(!strstr(l->value, c.secret));

      Alias::Del("tstalias");
      if(c.pre_name)
         Alias::Del(c.pre_name);
   }
}


static void test_fix1_bookmark_cases()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   xstring_c raw;
   ApiBookmarkEntry one;

   // F1: pathless URLs must not crash anywhere
   assert(svc.SetBookmark("p1", "ftp://host").ok());
   assert(svc.SetBookmark("p2", "ftp://alice:pw@host").ok());
   assert(svc.SetBookmark("p3", "sftp://host").ok());
   assert(svc.LookupValidatedBookmarkRawUrl("p1", &raw).ok());
   assert(svc.LookupValidatedBookmarkRawUrl("p2", &raw).ok());
   assert(!strcmp(raw, "ftp://alice@host"));
   assert(svc.LookupValidatedBookmarkRawUrl("p3", &raw).ok());
   assert(svc.GetBookmark("p2", &one).ok() && !strcmp(one.url, "ftp://alice@host"));
   lftp_bookmarks.Add("p4", "ftp://host");
   lftp_bookmarks.Add("p5", "ftp://alice:SECRET@host");
   assert(svc.LookupValidatedBookmarkRawUrl("p4", &raw).ok());
   assert(svc.LookupValidatedBookmarkRawUrl("p5", &raw).ok());
   assert(svc.GetBookmark("p5", &one).ok());
   assert(!strstr(one.url, "SECRET"));

   // F6: malformed schemes with credentials are masked whole
   lftp_bookmarks.Add("m1", "1://u:SECRET@h");
   lftp_bookmarks.Add("m2", "_://u:SECRET@h/");
   lftp_bookmarks.Add("m3", "x/1://u:SECRET@h");
   static const char *const m_names[] = { "m1", "m2", "m3" };
   xarray_p<ApiBookmarkEntry> &list = scratch_bm_list();
   assert(svc.ListBookmarks(list).ok());
   for(size_t i = 0; i < 3; i++) {
      assert(svc.GetBookmark(m_names[i], &one).ok());
      assert(!strcmp(one.url, "***"));
      const ApiBookmarkEntry *le = find_bm(list, m_names[i]);
      assert(le && !strcmp(le->url, "***"));
   }

   // F5: non-numeric port rejected, nothing stored
   assert(svc.SetBookmark("portbad", "ftp://a:pa/SECRET@h/x").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetBookmark("portbad", "ftp://h:abc/x").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.GetBookmark("portbad", &one).code == LFTP_API_ERR_NOT_FOUND);

   // F8: password cut out of the raw text, rest kept byte-for-byte
   assert(svc.SetBookmark("e1", "http://a:pw@h/p?q=1%262").ok());
   assert(svc.LookupValidatedBookmarkRawUrl("e1", &raw).ok());
   assert(!strcmp(raw, "http://a@h/p?q=1%262"));
   assert(svc.SetBookmark("e2", "ftp://a:pw@h/x%24y").ok());
   assert(svc.LookupValidatedBookmarkRawUrl("e2", &raw).ok());
   assert(!strcmp(raw, "ftp://a@h/x%24y"));

   const char *all[] = { "p1", "p2", "p3", "p4", "p5", "m1", "m2", "m3", "e1", "e2" };
   for(size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++)
      assert(svc.DeleteBookmark(all[i]).ok());
}

static void test_fix2_hosts_and_aliases()
{
   ApiPolicy policy;
   assert(policy.SetAllowTlsTrustMutation(true).ok());   // "set file:use-lock" below
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   xstring_c raw;

   static const char *const bad_urls[] = {
      "sftp://-oProxyCommand=touch%20%2Ftmp%2FPWN", "fish://-oProxyCommand=touch%20%2Ftmp%2FPWN",
      "sftp://-oX", "sftp://%2DoX", "sftp://%2doX", "SFTP://-oX", "Fish://-oX", "sftp://user@-oX",
      "sftp://user:pw@-oX:22", "fish://user@%2DoX/x", "ftp://-oX/x", "http://-x", "sftp://a b", "sftp://a%20b",
      "sftp://[::1", "sftp://a=b"
   };
   for(size_t i = 0; i < sizeof(bad_urls) / sizeof(bad_urls[0]); i++) {
      ApiStatus st = svc.SetBookmark("hb", bad_urls[i]);
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(!strstr(st.message, "oProxy"));
      assert(svc.DeleteBookmark("hb").code == LFTP_API_ERR_NOT_FOUND);
      lftp_bookmarks.Add("hs", bad_urls[i]);
      assert(svc.LookupValidatedBookmarkRawUrl("hs", &raw).code != LFTP_API_OK);
      lftp_bookmarks.Remove("hs");
   }
   static const char *const good_urls[] = {
      "sftp://host.example.com", "fish://user@host/x", "sftp://u:pw@10.0.0.1:22/x", "ftp://[::1]:21/x",
      "sftp://[fe80::1%25eth0]/x"
   };
   for(size_t i = 0; i < sizeof(good_urls) / sizeof(good_urls[0]); i++) {
      assert(svc.SetBookmark("gb", good_urls[i], true).ok());
      assert(svc.DeleteBookmark("gb").ok());
   }

   // aliases: option-like hosts in targets and scheme-less open
   static const char *const bad_alias[] = {
      "open sftp://-oProxyCommand=x", "open fish://-oX", "open %2DoProxyCommand=x", "open -oX", "open user@-oX",
      "open user:pw@-oX:22", "connect %2doX/dir", "open SFTP://-oX", "cd sftp://-oX/x", "open a_b;c"
   };
   for(size_t i = 0; i < sizeof(bad_alias) / sizeof(bad_alias[0]); i++) {
      ApiStatus st = svc.SetAlias("hx", bad_alias[i]);
      assert(st.code == LFTP_API_ERR_POLICY_DENIED);
      assert(Alias::Find("hx") == 0);
   }
   static const char *const good_alias[] = {
      "open mirror1", "open bob:pw@host/dir", "open host:21", "open alice@host:21", "open [::1]:21",
      "open -u alice,pw host.example.com", "open -p 21 host", "open ::1", "open host"
   };
   for(size_t i = 0; i < sizeof(good_alias) / sizeof(good_alias[0]); i++) {
      ApiStatus st = svc.SetAlias("hx", good_alias[i]);
      if(!st.ok()) {
         (void)fprintf(stderr, "good alias denied: %s\n", good_alias[i]);
         abort();
      }
      assert(svc.DeleteAlias("hx").ok());
   }

   // G3: set alias names are not URL targets
   static const char *const set_ok[] = {
      "set file:use-lock yes", "set file:charset utf-8", "set ftp:passive-mode on"
   };
   for(size_t i = 0; i < sizeof(set_ok) / sizeof(set_ok[0]); i++) {
      ApiStatus st = svc.SetAlias("hx", set_ok[i]);
      if(!st.ok() && ResType::types_by_name && ResType::types_by_name->lookup(strchr(set_ok[i], ' ') + 1) == 0) {
         // setting not registered in this link; denial for "unresolved" is expected
         continue;
      }
      if(!st.ok()) {
         (void)fprintf(stderr, "set alias denied: %s\n", set_ok[i]);
         abort();
      }
      assert(svc.DeleteAlias("hx").ok());
   }
   assert(svc.SetAlias("hx", "set cmd:default-protocol file").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetAlias("hx", "set cmd:default-protocol gopher").code == LFTP_API_ERR_POLICY_DENIED);
}

static void expect_set_alias(BookmarkAliasCacheService &svc, const char *name, const char *value,
                             lftp_api_err_t code)
{
   ApiStatus st = svc.SetAlias(name, value);
   if(st.code != code) {
      (void)fprintf(stderr, "SetAlias(%s, %s): code %d expected %d\n", name, value, st.code, code);
      abort();
   }
   if(code == LFTP_API_OK)
      assert(svc.DeleteAlias(name).ok());
   else
      assert(Alias::Find(name) == 0);
}

static void test_alias_crud_policy_and_redaction()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   assert(svc.SetAlias("ll", "cls -la").ok());
   assert(svc.SetAlias("myopen", "open ftp://bob:pw123@example.com/pub").ok());
   ApiAliasEntry e;
   assert(svc.GetAlias("myopen", &e).ok());
   assert(!strcmp(e.value, "open ftp://bob:***@example.com/pub"));
   assert(!strcmp(Alias::Find("myopen"), "open ftp://bob:pw123@example.com/pub"));
   xarray_p<ApiAliasEntry> &list = scratch_alias_list();
   assert(svc.ListAliases(list).ok());
   const ApiAliasEntry *l = find_alias(list, "myopen");
   assert(l && !strcmp(l->value, "open ftp://bob:***@example.com/pub"));
   l = find_alias(list, "ll");
   assert(l && !strcmp(l->value, "cls -la"));
   assert(svc.GetAlias("nonesuch", &e).code == LFTP_API_ERR_NOT_FOUND);

   // scheme-less credentials are masked on read
   assert(svc.SetAlias("o2", "open -u alice,pw host").ok());
   assert(svc.GetAlias("o2", &e).ok());
   assert(!strcmp(e.value, "open -u alice,*** ***"));
   assert(svc.DeleteAlias("o2").ok());

   assert(svc.DeleteAlias("ll").ok());
   assert(svc.DeleteAlias("ll").code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.DeleteAlias("myopen").ok());

   // Fix round 1: SetAlias is an allowlist (Tier 1 default)
   static const char *const denied[] = {
      "!id", "shell id", "source /tmp/rc", "edit foo", "module evil", "eval !id",
      "cls; !id", "cls | cat", "cls > /tmp/x", "cls &", "(cls)", "cls < x", "cls `id`",
      "cls #x", "cls \"x\"", "cls 'x'", "cls a\\b", "cls a!b", "echo hi!",
      // abbreviations, wrappers, commands outside the allowlist
      "sh id", "e", "o -u a h", "c x", "command get f", "command open -e!id", "command open x",
      "local quote touch x", "queue sh x", "repeat 5 cls", "at now cls", "glob cls *",
      "alias x open -e!id", "alias x cls", "bookmark add x", "bookmark add x --execute=!id",
      "bookmark import netscape", "bookmark edit", "get source.txt", "mirror src dst",
      "mirror --on-change=!id a b", "more f", "zcat f", "put f", "mget f", "pget f", "lcd /tmp",
      "torrent x", "quote x", "site x", "lftp --rcfile=/tmp/evil.rc", "lftp --r=x", "lftp --execute id",
      "debug", "sleep 1", "get1 x", "mmv a b", "suspend", "source f", "touch x", "ls module ; x",
      // open/connect option allowlist
      "open -e id", "open --exec=id", "open -e!id", "open -ce id", "open -f x", "open -Be id",
      "connect -c x", "open --execute=id host", "open -u -x host", "open -p -x host", "open --user -x host",
      "open -", "open --", "open -sX host", "open --lftp host", "open -dx host",
      "open file:///etc", "open file:///etc/passwd", "open bm:foo", "open slot:x", "open gopher://h",
      "open ftp://h/a%00b", "open ftp://h:abc/x", "cd file:///etc", "rm file:///etc/x",
      // set
      "set", "set sftp:connect-program /tmp/evil", "command set sftp:connect-program /tmp/evil",
      "set sftp:connect-prog x", "set fish:shell sh", "set -d x y", "set nosuch:var x",
      "set xfer:verify-command x", "set cmd:at-exit x", "set ssl:ca-file /x", "se ftp:passive-mode on",
      "set ftp:passive-mode on x; y"
   };
   for(size_t i = 0; i < sizeof(denied) / sizeof(denied[0]); i++)
      expect_set_alias(svc, "pwn", denied[i], LFTP_API_ERR_POLICY_DENIED);

   // o1 = open, then use it, in both orders
   assert(svc.SetAlias("o1", "open").ok());
   assert(svc.SetAlias("o2x", "o1 -e!id").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.SetAlias("o2x", "o1 -e id").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.DeleteAlias("o1").ok());
   assert(svc.SetAlias("o2x", "o1 -e!id").code == LFTP_API_ERR_POLICY_DENIED);
   // lead that is itself an alias is denied
   assert(svc.SetAlias("base1", "cls").ok());
   assert(svc.SetAlias("chain1", "base1 -la").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.DeleteAlias("base1").ok());

   // alias names that equal a built-in command are denied (field "name")
   static const char *const builtin_names[] = { "ls", "LS", "open", "cls", "mirror", "get", "shell", "!", "set" };
   for(size_t i = 0; i < sizeof(builtin_names) / sizeof(builtin_names[0]); i++) {
      ApiStatus bst = svc.SetAlias(builtin_names[i], "cls");
      assert(bst.code == LFTP_API_ERR_POLICY_DENIED);
      assert(bst.field && !strcmp(bst.field, "name"));
      assert(Alias::Find(builtin_names[i]) == 0);
   }

   static const char *const allowed[] = {
      "set ftp:passive-mode on", "cls -la", "ls", "recls -1", "cd /pub", "pwd", "echo hello", "user alice pw",
      "open ftp://bob:pw@example.com/pub", "open -u alice,pw host", "open -ualice,pw host", "open -p 21 host",
      "open -p21 host", "open --user=a --password=b host", "open --user a --password b --port 21 host",
      "open -B -d host", "connect --no-bookmark host", "open alice@host:21", "kill all", "cache flush",
      "scache", "jobs", "wait", "close", "exit", "du -s /x", "find /x", "mkdir -p /x", "rm /x", "mv a b",
      "cat f", "OPEN host", "CLS"
   };
   for(size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++)
      expect_set_alias(svc, "ok", allowed[i], LFTP_API_OK);

   // validation errors
   expect_set_alias(svc, "bad name", "cls", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc, "a;b", "cls", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc, "a\"b", "cls", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc, "a'b", "cls", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc, "a(b", "cls", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc, "", "cls", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc, "x", "cls\nshell id", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc, "x", "cls\r", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc, "x", "cls\x01", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc, "x", "", LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetAlias("x", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetAlias(0, "cls").code == LFTP_API_ERR_INVALID_ARGUMENT);

   // Errors never echo the value
   ApiStatus st = svc.SetAlias("pwn", "open ftp://u:topsecret@h; !id");
   assert(st.code == LFTP_API_ERR_POLICY_DENIED);
   assert(!strstr(st.message, "topsecret") && (!st.field || !strstr(st.field, "topsecret")));

   // Host-exec unlocked policy
   ApiPolicy hx;
   assert(hx.SetAllowHostExec(true).ok());
   BookmarkAliasCacheService svc2(hx);
   expect_set_alias(svc2, "sh_ls", "shell ls", LFTP_API_OK);
   expect_set_alias(svc2, "ls", "shell ls", LFTP_API_OK);
   expect_set_alias(svc2, "sh_ls", "!ls", LFTP_API_OK);
   expect_set_alias(svc2, "sh_ls", "cls; !id", LFTP_API_OK);
   expect_set_alias(svc2, "sh_ls", "shell ls\n", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc2, "sh_ls", "shell ls\r", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc2, "sh\n_ls", "shell ls", LFTP_API_ERR_INVALID_ARGUMENT);
   expect_set_alias(svc2, "sh\r_ls", "shell ls", LFTP_API_ERR_INVALID_ARGUMENT);
}

static void test_lscache_status_flush_and_atomic_config()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   FileAccess::cache->Flush();
   SMTaskRef<FileAccess> fa(FileAccess::New("ftp", "lscache2.example.com"));
   assert(fa.get() != 0);
   static const char kListing[] = "drwxr-xr-x 2 ftp ftp 4096 Jan 01 00:00 pub\r\n";
   FileAccess::cache->Add(fa, "", FileAccess::LONG_LIST, FileAccess::OK, kListing,
                          static_cast<int>(sizeof(kListing) - 1));

   ApiCacheStatus s;
   assert(svc.GetCacheStatus(&s).ok());
   assert(s.entry_count >= 1);
   assert(s.bytes_used > 0);
   assert(s.enabled);

   assert(svc.ConfigureCache(0, 4096, "10m", "30s", 1).ok());
   assert(svc.GetCacheStatus(&s).ok());
   assert(!s.enabled);
   assert(s.max_bytes == 4096);
   assert(!strcmp(s.expire, "10m"));
   assert(!strcmp(s.expire_negative, "30s"));
   assert(s.cache_empty_listings);

   // invalid values must not partially mutate anything
   assert(svc.ConfigureCache(1, 8192, "bad-interval", "5m", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ConfigureCache(1, 8192, "5m", "bad-interval", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ConfigureCache(1, -5, "5m", "5m", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ConfigureCache(2, 8192, "5m", "5m", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.ConfigureCache(1, 8192, "5m", "5m", 7).code == LFTP_API_ERR_INVALID_ARGUMENT);
   // the interval parser ignores trailing text: a newline there would become a second
   // command in a sourced "set" dump
   static const char *const injected[] = { "inf\n!id #", "1h\n!id", "1h\r", "1h\x7f" };
   for(size_t i = 0; i < sizeof(injected) / sizeof(injected[0]); i++) {
      ApiStatus st = svc.ConfigureCache(1, 8192, injected[i], "5m", 0);
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(!strstr(st.message.get(), "!id"));
      st = svc.ConfigureCache(1, 8192, "5m", injected[i], 0);
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(!strstr(st.message.get(), "!id"));
   }
   assert(svc.GetCacheStatus(&s).ok());
   assert(!s.enabled);
   assert(s.max_bytes == 4096);
   assert(!strcmp(s.expire, "10m"));
   assert(!strcmp(s.expire_negative, "30s"));
   assert(s.cache_empty_listings);

   // unchanged markers
   assert(svc.ConfigureCache(-1, -1, 0, 0, -1).ok());
   assert(svc.GetCacheStatus(&s).ok());
   assert(!s.enabled && s.max_bytes == 4096 && !strcmp(s.expire, "10m"));

   // restore defaults
   assert(svc.ConfigureCache(1, 16L * 1024 * 1024, "60m", "1m", 0).ok());
   assert(svc.GetCacheStatus(&s).ok());
   assert(s.enabled && s.max_bytes == 16L * 1024 * 1024 && !s.cache_empty_listings);

   assert(svc.FlushCache().ok());
   assert(svc.GetCacheStatus(&s).ok());
   assert(s.entry_count == 0);
   assert(s.bytes_used == 0);
}

static void test_alias_set_refuses_bookmark_and_slot_proxy_values()
{
   ApiPolicy policy;
   assert(policy.SetAllowLoginRouting(true).ok());   // the proxy check, behind the switch
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   lftp_bookmarks.Add("loop", "bm:loop");   // self-referential: ParsedURL expansion never terminates

   assert(ResType::types_by_name && ResType::types_by_name->lookup("http:proxy") != 0);
   assert(svc.SetAlias("px", "set http:proxy http://proxy.example.com:3128").ok());   // control: the setting resolves
   assert(svc.DeleteAlias("px").ok());
   static const char *const bad[] = {
      "set http:proxy bm:loop", "set https:proxy BM:loop", "set ftp:proxy bm://loop/x", "set hftp:proxy slot:main",
      "set http:proxy SLOT://main"
   };
   for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
      ApiStatus st = svc.SetAlias("px", bad[i]);
      assert(st.code == LFTP_API_ERR_POLICY_DENIED);
      assert(Alias::Find("px") == 0);
   }
   lftp_bookmarks.Remove("loop");
}

static void test_alias_set_destination_directory_requires_absolute_path()
{
   char tmpl[] = "/tmp/lftp-api-dd-XXXXXX";
   char *dir = mkdtemp(tmpl);
   assert(dir != 0);
   char *canon = realpath(dir, 0);
   assert(canon != 0);
   xstring sub;
   sub.setf("%s/sub", canon);
   assert(mkdir(sub, 0700) == 0);

   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(canon).ok());
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   char *saved_cwd = getcwd(0, 0);
   assert(saved_cwd != 0);
   assert(chdir(canon) == 0);

   assert(ResType::types_by_name && ResType::types_by_name->lookup("xfer:destination-directory") != 0);
   static const char *const bad[] = {
      "set xfer:destination-directory file:/etc", "set xfer:destination-directory ftp://host/x",
      "set xfer:destination-directory bm:loop", "set xfer:destination-directory slot:x",
      "set xfer:destination-directory ~/x", "set xfer:destination-directory ~root",
      "set xfer:destination-directory sub", "set xfer:destination-directory ./sub",
      "set xfer:destination-directory /etc"
   };
   for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
      expect_set_alias(svc, "dd", bad[i], LFTP_API_ERR_POLICY_DENIED);

   xstring good;
   good.setf("set xfer:destination-directory %s", sub.get());
   expect_set_alias(svc, "dd", good, LFTP_API_OK);
   expect_set_alias(svc, "dd", "set xfer:destination-directory", LFTP_API_OK);

   assert(chdir(saved_cwd) == 0);
   free(saved_cwd);
   assert(rmdir(sub) == 0);
   assert(rmdir(canon) == 0);
   free(canon);
}

// ---------------------------------------------------------------------------
// The bookmark file. main() runs everything with LFTP_HOME set to a directory
// of its own.
// ---------------------------------------------------------------------------

static xstring bm_path, bm_new_path, bm_saved_path;

static void put_file(const char *path, const char *text)
{
   FILE *f = fopen(path, "w");
   assert(f != 0);
   assert(fputs(text, f) >= 0);
   assert(fclose(f) == 0);
}

static void get_file(const char *path, xstring &out)
{
   out.set("");
   int fd = open(path, O_RDONLY);
   assert(fd >= 0);
   char buf[512];
   ssize_t n;
   while((n = read(fd, buf, sizeof(buf))) > 0)
      out.append(buf, static_cast<int>(n));
   assert(n == 0);
   assert(close(fd) == 0);
}

static void expect_file(const char *path, const char *text)
{
   xstring got;
   get_file(path, got);
   if(strcmp(got, text) != 0) {
      (void)fprintf(stderr, "%s holds '%s', not '%s'\n", path, got.get(), text);
      abort();
   }
}

static bool exists(const char *path)
{
   struct stat st;
   return lstat(path, &st) == 0;
}

// A new modification time, so that the next look at the file reads it again.
static void mark_changed(const char *path)
{
   static time_t when = 1000000;
   struct utimbuf t;
   t.actime = t.modtime = ++when;
   assert(utime(path, &t) == 0);
}

// Forks a process which holds the write lock of the file until *release is
// closed or, with `seconds`, for that long.
static pid_t hold_lock(const char *path, int *release, unsigned seconds)
{
   int ready[2], done[2];
   assert(pipe(ready) == 0 && pipe(done) == 0);
   pid_t pid = fork();
   assert(pid >= 0);
   if(pid == 0) {
      close(ready[0]);
      close(done[1]);
      alarm(30);
      int fd = open(path, O_RDWR);
      struct flock lk;
      memset(&lk, 0, sizeof(lk));
      lk.l_type = F_WRLCK;
      lk.l_whence = SEEK_SET;
      char c = (fd >= 0 && fcntl(fd, F_SETLK, &lk) == 0) ? 'y' : 'n';
      if(write(ready[1], &c, 1) != 1)
         _exit(1);
      if(seconds)
         sleep(seconds);
      else if(read(done[0], &c, 1) < 0)
         _exit(1);
      _exit(0);
   }
   close(ready[1]);
   close(done[0]);
   char c = 0;
   assert(read(ready[0], &c, 1) == 1 && c == 'y');
   close(ready[0]);
   *release = done[1];
   return pid;
}

static void wait_ok(pid_t pid)
{
   int status = 0;
   assert(waitpid(pid, &status, 0) == pid);
   assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static double now_seconds()
{
   struct timeval tv;
   assert(gettimeofday(&tv, 0) == 0);
   return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6;
}

static void test_locked_bookmark_file_is_a_conflict()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   SessionSlotService sessions(policy, svc);

   put_file(bm_path, "held\tftp://h.invalid/x\n");
   mark_changed(bm_path);
   ApiBookmarkEntry e;
   assert(svc.GetBookmark("held", &e).ok());

   // an unchanged file needs no lock
   int release = -1;
   pid_t pid = hold_lock(bm_path, &release, 0);
   assert(svc.GetBookmark("held", &e).ok());

   mark_changed(bm_path);
   int saved_err = dup(2);
   FILE *err = tmpfile();
   assert(saved_err >= 0 && err != 0 && dup2(fileno(err), 2) == 2);
   const double start = now_seconds();
   const ApiStatus get = svc.GetBookmark("held", &e);
   xarray_p<ApiBookmarkEntry> &list = scratch_bm_list();
   const ApiStatus ls = svc.ListBookmarks(list);
   const ApiStatus set = svc.SetBookmark("other", "ftp://h.invalid/y");
   const ApiStatus del = svc.DeleteBookmark("held");
   ApiSessionOpenParams p;
   p.url_or_host.set("held");
   p.verify = false;
   ApiSessionInfo info;
   const ApiStatus open_st = sessions.OpenSession(p, &info);
   const double took = now_seconds() - start;
   assert(dup2(saved_err, 2) == 2);
   close(saved_err);

   const ApiStatus *all[] = { &get, &ls, &set, &del, &open_st };
   for(size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
      if(all[i]->code != LFTP_API_ERR_CONFLICT) {
         (void)fprintf(stderr, "locked file, call %d: code %d\n", static_cast<int>(i), all[i]->code);
         abort();
      }
      assert(strstr(all[i]->message, "in use") != 0);
   }
   // each call takes well under 100 ms; 5 s of waiting is the fault
   assert(took < 1.0);
   assert(fseek(err, 0, SEEK_END) == 0 && ftell(err) == 0);
   assert(fclose(err) == 0);
   // memory keeps what was read before
   assert(lftp_bookmarks.KeyValueDB::Lookup("held") != 0);

   close(release);
   wait_ok(pid);
   assert(svc.GetBookmark("held", &e).ok());
   assert(svc.GetBookmark("other", &e).code == LFTP_API_ERR_NOT_FOUND);
   expect_file(bm_path, "held\tftp://h.invalid/x\n");

   // the command line waits for the lock, as before
   pid = hold_lock(bm_path, &release, 1);
   lftp_bookmarks.Add("waited", "ftp://h.invalid/w");
   close(release);
   wait_ok(pid);
   assert(svc.GetBookmark("waited", &e).ok());
   assert(unlink(bm_path) == 0);
}

static void expect_write_error(const ApiStatus &st)
{
   if(st.code != LFTP_API_ERR_INTERNAL) {
      (void)fprintf(stderr, "a failed write gave code %d\n", st.code);
      abort();
   }
   assert(!strchr(st.message, '/'));   // no path
}

static void test_a_failed_write_keeps_file_and_memory()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   ApiBookmarkEntry e;

   const char *const old = "kept\tftp://h.invalid/x\n";
   put_file(bm_path, old);
   mark_changed(bm_path);

   // the new text cannot be written beside the file
   assert(mkdir(bm_new_path, 0700) == 0);
   expect_write_error(svc.SetBookmark("added", "ftp://h.invalid/y"));
   expect_write_error(svc.SetBookmark("kept", "ftp://h.invalid/z"));
   expect_write_error(svc.DeleteBookmark("kept"));
   assert(strstr(svc.DeleteBookmark("kept").message, "bookmarks.new beside the bookmark file is in the way"));
   expect_file(bm_path, old);
   assert(svc.GetBookmark("kept", &e).ok() && !strcmp(e.url, "ftp://h.invalid/x"));
   assert(svc.GetBookmark("added", &e).code == LFTP_API_ERR_NOT_FOUND);
   assert(rmdir(bm_new_path) == 0);

   // a leftover file of that name is moved out of the way; the file grows and shrinks
   put_file(bm_new_path, "leftover");
   assert(svc.SetBookmark("added", "ftp://h.invalid/a/long/path/which/makes/the/file/grow").ok());
   assert(!exists(bm_new_path));
   expect_file(bm_saved_path, "leftover");
   assert(unlink(bm_saved_path) == 0);
   expect_file(bm_path, "added\tftp://h.invalid/a/long/path/which/makes/the/file/grow\n"
                        "kept\tftp://h.invalid/x\n");
   assert(svc.DeleteBookmark("added").ok());
   assert(!exists(bm_new_path));
   expect_file(bm_path, old);

   // the file cannot be opened or read
   assert(unlink(bm_path) == 0);
   assert(mkdir(bm_path, 0700) == 0);
   mark_changed(bm_path);
   expect_write_error(svc.SetBookmark("added", "ftp://h.invalid/y"));
   expect_write_error(svc.GetBookmark("kept", &e));
   assert(lftp_bookmarks.KeyValueDB::Lookup("kept") != 0);
   assert(rmdir(bm_path) == 0);

   // a symbolic link stays one
   xstring target;
   target.setf("%s.target", bm_path.get());
   put_file(target, old);
   assert(symlink(target, bm_path) == 0);
   mark_changed(target);
   assert(svc.SetBookmark("added", "ftp://h.invalid/y").ok());
   struct stat st;
   assert(lstat(bm_path, &st) == 0 && S_ISLNK(st.st_mode));
   expect_file(target, "added\tftp://h.invalid/y\nkept\tftp://h.invalid/x\n");
   assert(unlink(bm_path) == 0 && unlink(target) == 0);

   // a link to a device, which cannot be truncated, is written as before
   assert(symlink("/dev/null", bm_path) == 0);
   assert(svc.SetBookmark("added", "ftp://h.invalid/y").ok());
   assert(unlink(bm_path) == 0);

   // a new file is private
   assert(svc.SetBookmark("added", "ftp://h.invalid/y").ok());
   assert(stat(bm_path, &st) == 0 && (st.st_mode & 077) == 0);
   assert(unlink(bm_path) == 0);
}

// A limit on the size of files stops the write of the new text.
static void test_a_full_disk_keeps_file_and_memory()
{
   const char *const old = "kept\tftp://h.invalid/x\n";
   put_file(bm_path, old);
   mark_changed(bm_path);
   pid_t pid = fork();
   assert(pid >= 0);
   if(pid == 0) {
      ApiPolicy policy;
      policy.Seal();
      BookmarkAliasCacheService svc(policy);
      ApiBookmarkEntry e;
      assert(svc.GetBookmark("kept", &e).ok());
      struct rlimit r;
      r.rlim_cur = r.rlim_max = strlen(old) + 4;
      assert(signal(SIGXFSZ, SIG_IGN) != SIG_ERR && setrlimit(RLIMIT_FSIZE, &r) == 0);
      expect_write_error(svc.SetBookmark("added", "ftp://h.invalid/a/long/path"));
      expect_file(bm_path, old);
      assert(!exists(bm_new_path));
      assert(svc.GetBookmark("added", &e).code == LFTP_API_ERR_NOT_FOUND);
      _exit(0);
   }
   wait_ok(pid);
   assert(unlink(bm_path) == 0);
}

// The file itself cannot grow while the new text beside it can be written: only
// Linux can make such a file (a sealed memory file).
static void test_a_file_which_cannot_grow_stays_as_it_was()
{
#if defined(__linux__) && defined(F_SEAL_GROW)
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   ApiBookmarkEntry e;

   const char *const old = "kept\tftp://h.invalid/x\n";
   int fd = memfd_create("bookmarks", MFD_ALLOW_SEALING);
   assert(fd >= 0);
   assert(write(fd, old, strlen(old)) == static_cast<ssize_t>(strlen(old)));
   assert(fcntl(fd, F_ADD_SEALS, F_SEAL_GROW) == 0);
   xstring link;
   link.setf("/proc/self/fd/%d", fd);
   assert(symlink(link, bm_path) == 0);
   mark_changed(bm_path);

   assert(svc.GetBookmark("kept", &e).ok());
   const ApiStatus st = svc.SetBookmark("added", "ftp://h.invalid/a/long/path");
   assert(st.code == LFTP_API_ERR_POLICY_DENIED);   // EPERM
   expect_file(bm_path, old);
   assert(!exists(bm_new_path));
   assert(svc.GetBookmark("added", &e).code == LFTP_API_ERR_NOT_FOUND);
   close(fd);
   assert(unlink(bm_path) == 0);
#endif
}

// Whether a child process gets a lock of that type on the file at once.
static bool lock_is_free(const char *path, short type)
{
   pid_t pid = fork();
   assert(pid >= 0);
   if(pid == 0) {
      int fd = open(path, O_RDWR);
      struct flock lk;
      memset(&lk, 0, sizeof(lk));
      lk.l_type = type;
      lk.l_whence = SEEK_SET;
      _exit(fd < 0 ? 2 : fcntl(fd, F_SETLK, &lk) == 0 ? 0 : 1);
   }
   int status = 0;
   assert(waitpid(pid, &status, 0) == pid);
   assert(WIFEXITED(status) && WEXITSTATUS(status) < 2);
   return WEXITSTATUS(status) == 0;
}

// The lowest free descriptor: it stays the same if nothing is left open.
static int next_fd()
{
   int fd = open("/dev/null", O_RDONLY);
   assert(fd >= 0);
   assert(close(fd) == 0);
   return fd;
}

// One way of reading the bookmarks; its name.
static const char *read_bookmarks(BookmarkAliasCacheService &svc, int reader)
{
   ApiBookmarkEntry e;
   xstring_c raw;
   switch(reader) {
   case 0:
      lftp_bookmarks.Rewind();
      for(const char *k = lftp_bookmarks.CurrentKey(); k; k = lftp_bookmarks.CurrentKey())
         if(!lftp_bookmarks.Next())
            break;
      return "Rewind (completion)";
   case 1:
      (void)lftp_bookmarks.UserLoad();
      return "UserLoad";
   case 2:
      assert(lftp_bookmarks.Lookup("held") != 0);
      return "Lookup";
   case 3: {
      xstring_ca text(lftp_bookmarks.Format());
      return "Format";
   }
   case 4: {
      xstring_ca text(lftp_bookmarks.FormatHidePasswords());
      return "FormatHidePasswords";
   }
   case 5: {
      ParsedURL u("bm:held");
      assert(u.proto && !strcmp(u.proto, "ftp"));
      return "a bm: URL";
   }
   case 6:
      assert(url::path_index("bm:held/x") > 0);
      return "url::path_index";
   case 7:
      assert(lftp_bookmarks.Sync(false) == 0);
      return "Sync";
   case 8: {
      xarray_p<ApiBookmarkEntry> &list = scratch_bm_list();
      assert(svc.ListBookmarks(list).ok());
      return "the API's list";
   }
   case 9:
      assert(svc.GetBookmark("held", &e).ok());
      return "the API's get";
   case 10:
      assert(svc.LookupValidatedBookmarkRawUrl("held", &raw).ok());
      return "the API's look-up for a session";
   case 11:
      assert(svc.DeleteBookmark("missing").code == LFTP_API_ERR_NOT_FOUND);
      return "the API's delete of nothing";
   case 12:
      assert(svc.SetBookmark("over", "ftp://h.invalid/").code == LFTP_API_ERR_RATE_LIMITED);
      return "the API's count";
   default:
      return 0;
   }
}

static void test_no_lock_stays_after_a_read()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   // a full file, so that a new name is counted and refused
   xstring text;
   text.set("held\tftp://h.invalid/x\n");
   for(int i = 1; i < 1000; i++)
      text.appendf("n%04d\tftp://h.invalid/\n", i);

   static const char *const sync[] = { "yes", "no" };
   for(int s = 0; s < 2; s++) {
      assert(ResMgr::Set("bmk:auto-sync", 0, sync[s]) == 0);
      // without auto-sync only completion and "bookmark load" read the file
      const int readers = s == 0 ? 13 : 2;
      for(int i = 0; i < readers; i++) {
         put_file(bm_path, text);
         mark_changed(bm_path);
         lftp_bookmarks.Empty();
         const int before = next_fd();
         const char *name = read_bookmarks(svc, i);
         assert(name != 0);
         if(!lock_is_free(bm_path, F_WRLCK) || next_fd() != before) {
            (void)fprintf(stderr, "a lock or an open file stays after %s (auto-sync %s)\n", name, sync[s]);
            abort();
         }
         assert(lftp_bookmarks.KeyValueDB::Lookup("held") != 0);   // it was read
      }
   }
   assert(ResMgr::Set("bmk:auto-sync", 0, "yes") == 0);
   assert(unlink(bm_path) == 0);
}

static int probe_reads, probe_writes, probe_copies;
static int sync_error;   // 0: the rewritten file reaches the disk
static int copy_error;   // 0: the copy beside it does
static int sync_interrupts, copy_interrupts;   // so often EINTR comes first
static const char *untouched;   // if set, the file when the copy is put on disk

static void expect_write_lock()
{
   if(lock_is_free(bm_path, F_RDLCK)) {   // not even a reader may get in
      (void)fprintf(stderr, "no write lock is held (after %d reads, %d rewrites)\n", probe_reads, probe_writes);
      abort();
   }
}

static void probe_read()
{
   probe_reads++;
   expect_write_lock();
}

static bool is_bookmark_file(int fd)
{
   struct stat a, b;
   return fstat(fd, &a) == 0 && stat(bm_path, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

// In a child, as any close() of the file here would give the lock up.
static void expect_file_under_lock(const char *path, const char *text)
{
   pid_t pid = fork();
   assert(pid >= 0);
   if(pid == 0) {
      expect_file(path, text);
      _exit(0);
   }
   wait_ok(pid);
}

static int probe_sync(int fd)
{
   const bool file = is_bookmark_file(fd);
   (file ? probe_writes : probe_copies)++;
   expect_write_lock();
   if(!file && untouched)
      expect_file_under_lock(bm_path, untouched);
   int &interrupts = file ? sync_interrupts : copy_interrupts;
   if(interrupts > 0) {
      interrupts--;
      errno = EINTR;
      return -1;
   }
   const int error = file ? sync_error : copy_error;
   if(!error)
      return 0;
   errno = error;
   return -1;
}

static void set_probes(bool on)
{
   probe_reads = probe_writes = probe_copies = 0;
   sync_error = copy_error = sync_interrupts = copy_interrupts = 0;
   untouched = 0;
   Bookmark::read_for_change = on ? probe_read : 0;
   Bookmark::sync_file = on ? probe_sync : fsync;
}

static void test_the_write_lock_is_held_during_a_change()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   put_file(bm_path, "kept\tftp://h.invalid/x\n");
   mark_changed(bm_path);
   set_probes(true);
   assert(svc.SetBookmark("added", "ftp://h.invalid/a/long/path").ok());   // grows
   assert(svc.DeleteBookmark("added").ok());                               // shrinks
   // The API has read a changed file before it takes the write lock. A change
   // by the command line reads it under that lock.
   put_file(bm_path, "kept\tftp://h.invalid/x\nother\tftp://h.invalid/o\n");
   mark_changed(bm_path);
   assert(lftp_bookmarks.Add("typed", "ftp://h.invalid/y") == 0);
   assert(lftp_bookmarks.KeyValueDB::Lookup("other") != 0);   // it was read
   mark_changed(bm_path);
   assert(lftp_bookmarks.Remove("typed") == 0);
   assert(lftp_bookmarks.UserSave() == 0);   // writes the memory, reads nothing
   assert(probe_reads == 4 && probe_writes == 5 && probe_copies == 5);
   assert(lock_is_free(bm_path, F_WRLCK));
   set_probes(false);
   assert(unlink(bm_path) == 0);
}

// The message of a failure which may have damaged the file.
static void expect_damage_told(const char *text)
{
   const char *home = getenv("LFTP_HOME");
   assert(home != 0);
   if(!strstr(text, "may be damaged") || !strstr(text, "bookmarks.new") || strstr(text, home)) {
      (void)fprintf(stderr, "the damage is not told as it should be: %s\n", text);
      abort();
   }
}

static void expect_damaged(const ApiStatus &st, lftp_api_err_t code)
{
   if(st.code != code) {
      (void)fprintf(stderr, "a rewrite which is not on the disk gave code %d\n", st.code);
      abort();
   }
   expect_damage_told(st.message);
}

static void capture_begin(FILE **to, int *saved)
{
   *to = tmpfile();
   *saved = dup(2);
   assert(*to != 0 && *saved >= 0 && dup2(fileno(*to), 2) == 2);
}

static void capture_end(FILE *to, int saved, xstring &out)
{
   assert(dup2(saved, 2) == 2);
   assert(close(saved) == 0);
   assert(fseek(to, 0, SEEK_SET) == 0);
   char buf[1024];
   const size_t n = fread(buf, 1, sizeof(buf), to);
   out.nset(buf, static_cast<int>(n));
   assert(fclose(to) == 0);
}

// The rewritten file is put on the disk before the copy beside it goes.
static void test_a_rewrite_which_is_not_on_the_disk()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   ApiBookmarkEntry e;

   const char *const old = "kept\tftp://h.invalid/x\n";
   const char *const both = "added\tftp://h.invalid/y\nkept\tftp://h.invalid/x\n";
   put_file(bm_path, old);
   mark_changed(bm_path);
   assert(svc.GetBookmark("kept", &e).ok());
   set_probes(true);

   // a file system which has no such thing is no failure
   static const int none[] = { EINVAL, ENOTSUP };
   for(size_t i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
      sync_error = none[i];
      assert(svc.SetBookmark("added", "ftp://h.invalid/y").ok());
      assert(!exists(bm_new_path));
      assert(svc.DeleteBookmark("added").ok());
      expect_file(bm_path, old);
   }

   sync_error = EIO;
   expect_damaged(svc.SetBookmark("added", "ftp://h.invalid/y"), LFTP_API_ERR_INTERNAL);
   assert(lftp_bookmarks.KeyValueDB::Lookup("added") == 0);
   expect_file(bm_new_path, both);   // the full copy stays

   // the next change moves the copy aside and does not delete it
   sync_error = 0;
   put_file(bm_path, "kept\tftp://h.inva");   // as a damaged file
   mark_changed(bm_path);
   assert(svc.SetBookmark("next", "ftp://h.invalid/n").ok());
   assert(!exists(bm_new_path));
   expect_file(bm_saved_path, both);
   assert(unlink(bm_saved_path) == 0);

   sync_error = EROFS;
   expect_damaged(svc.DeleteBookmark("next"), LFTP_API_ERR_POLICY_DENIED);

   // the command line says the same
   sync_error = EIO;
   FILE *to = 0;
   int saved = -1;
   xstring printed;
   capture_begin(&to, &saved);
   const int added = lftp_bookmarks.Add("typed", "ftp://h.invalid/t");
   capture_end(to, saved, printed);
   assert(added == EIO);
   expect_damage_told(printed);
   assert(unlink(bm_saved_path) == 0);   // else the next change is refused
   capture_begin(&to, &saved);
   const int written = lftp_bookmarks.UserSave();
   capture_end(to, saved, printed);
   assert(written == EIO);
   expect_damage_told(printed);

   // and nothing of the kind when the file was not touched
   assert(unlink(bm_new_path) == 0 && mkdir(bm_new_path, 0700) == 0);
   sync_error = 0;
   capture_begin(&to, &saved);
   const int blocked = lftp_bookmarks.Add("typed", "ftp://h.invalid/t");
   capture_end(to, saved, printed);
   assert(blocked != 0 && strstr(printed, "writing failed") != 0 && !strstr(printed, "damaged"));
   const ApiStatus st = svc.SetBookmark("typed", "ftp://h.invalid/t");
   expect_write_error(st);
   assert(!strstr(st.message, "damaged"));

   set_probes(false);
   assert(rmdir(bm_new_path) == 0 && unlink(bm_path) == 0);
   (void)unlink(bm_saved_path);
}

// The text of a refusal because both copies are there.
static void expect_both_told(const char *text)
{
   if(!strstr(text, "bookmarks.new") || !strstr(text, "bookmarks.saved")
      || !strstr(text, "move one of the two away or remove it") || !strstr(text, "over bookmarks")) {
      (void)fprintf(stderr, "both copies are not named: %s\n", text);
      abort();
   }
}

// Every kind of change is refused, and the file, both copies and the memory
// stay as they are. Reading goes on.
static void expect_changes_refused(BookmarkAliasCacheService &svc)
{
   xstring file, copy, saved;
   get_file(bm_path, file);
   get_file(bm_new_path, copy);
   get_file(bm_saved_path, saved);
   ApiBookmarkEntry e;
   assert(svc.GetBookmark("kept", &e).ok());

   const ApiStatus set = svc.SetBookmark("refused", "ftp://h.invalid/r");
   if(set.ok()) {
      (void)fprintf(stderr, "a change went through with both copies there\n");
      abort();
   }
   expect_write_error(set);
   expect_both_told(set.message);
   const ApiStatus del = svc.DeleteBookmark("kept");
   expect_write_error(del);
   expect_both_told(del.message);

   FILE *to = 0;
   int saved_err = -1;
   xstring printed;
   capture_begin(&to, &saved_err);
   const int added = lftp_bookmarks.Add("refused", "ftp://h.invalid/r");
   capture_end(to, saved_err, printed);
   assert(added != 0);
   expect_both_told(printed);
   capture_begin(&to, &saved_err);
   const int written = lftp_bookmarks.UserSave();
   capture_end(to, saved_err, printed);
   assert(written != 0);
   expect_both_told(printed);

   assert(lftp_bookmarks.KeyValueDB::Lookup("refused") == 0);
   assert(svc.GetBookmark("kept", &e).ok());
   expect_file(bm_path, file);
   expect_file(bm_new_path, copy);
   expect_file(bm_saved_path, saved);
}

// A copy which an earlier change left behind may be the only good one.
static void test_a_leftover_copy_is_kept()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   const char *const old = "kept\tftp://h.invalid/x\n";
   put_file(bm_path, old);
   mark_changed(bm_path);
   put_file(bm_new_path, "the good copy\n");
   assert(svc.SetBookmark("added", "ftp://h.invalid/y").ok());
   assert(!exists(bm_new_path));
   expect_file(bm_saved_path, "the good copy\n");
   assert(svc.DeleteBookmark("added").ok());
   expect_file(bm_saved_path, "the good copy\n");
   expect_file(bm_path, old);

   // what is no regular file of ours under that name stops the change
   xstring other;
   other.setf("%s.other", bm_path.get());
   put_file(other, "other\n");
   assert(symlink(other, bm_new_path) == 0);
   const ApiStatus st_link = svc.SetBookmark("added", "ftp://h.invalid/y");
   expect_write_error(st_link);
   if(!strstr(st_link.message, "bookmarks.new") || !strstr(st_link.message, "in the way")
      || !strstr(st_link.message, "good copy") || !strstr(st_link.message, "look at it first")) {
      (void)fprintf(stderr, "what is in the way is not named: %s\n", st_link.message.get());
      abort();
   }
   struct stat st;
   assert(lstat(bm_new_path, &st) == 0 && S_ISLNK(st.st_mode));
   expect_file(other, "other\n");
   expect_file(bm_path, old);
   expect_file(bm_saved_path, "the good copy\n");
   assert(unlink(bm_new_path) == 0 && unlink(other) == 0);

   // if it cannot be moved, it stays and nothing is changed
   assert(unlink(bm_saved_path) == 0 && mkdir(bm_saved_path, 0700) == 0);
   put_file(bm_new_path, "the good copy\n");
   expect_write_error(svc.SetBookmark("added", "ftp://h.invalid/y"));
   expect_file(bm_new_path, "the good copy\n");
   expect_file(bm_path, old);
   assert(rmdir(bm_saved_path) == 0 && unlink(bm_new_path) == 0 && unlink(bm_path) == 0);
}

// A leftover never takes the place of "bookmarks.saved": the second copy of two
// failed rewrites may be made from a damaged file.
static void test_two_failed_rewrites_keep_both_copies()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   put_file(bm_path, "kept\tftp://h.invalid/x\n");
   mark_changed(bm_path);
   set_probes(true);
   sync_error = EIO;
   const ApiStatus first_st = svc.SetBookmark("one", "ftp://h.invalid/1");
   expect_damaged(first_st, LFTP_API_ERR_INTERNAL);
   if(!strstr(first_st.message, "bookmarks.saved after the next change")) {
      (void)fprintf(stderr, "that the copy moves is not told: %s\n", first_st.message.get());
      abort();
   }
   xstring first, second;
   get_file(bm_new_path, first);

   put_file(bm_path, "kept\tftp://h.invalid/mixed\n");   // as a damaged file
   mark_changed(bm_path);
   const ApiStatus second_st = svc.SetBookmark("two", "ftp://h.invalid/2");
   expect_damaged(second_st, LFTP_API_ERR_INTERNAL);
   expect_file(bm_saved_path, first);
   // this time the copy stays where it is
   assert(!strstr(second_st.message, "after the next change") && strstr(second_st.message, "refused"));
   get_file(bm_new_path, second);
   expect_both_told(second_st.message);

   sync_error = 0;
   expect_changes_refused(svc);
   expect_file(bm_saved_path, first);
   expect_file(bm_new_path, second);

   // the user removes one of the two, and changes work again
   assert(unlink(bm_saved_path) == 0);
   assert(svc.SetBookmark("third", "ftp://h.invalid/3").ok());
   assert(!exists(bm_new_path));
   expect_file(bm_saved_path, second);

   set_probes(false);
   assert(unlink(bm_saved_path) == 0 && unlink(bm_path) == 0);
}

// As a process leaves it which is killed while it writes the copy.
static void test_a_partial_copy_does_not_replace_a_good_one()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   put_file(bm_path, "kept\tftp://h.invalid/x\n");
   mark_changed(bm_path);
   put_file(bm_saved_path, "the good copy\n");
   put_file(bm_new_path, "kept\tftp://h.inv");
   expect_changes_refused(svc);
   expect_file(bm_saved_path, "the good copy\n");

   assert(unlink(bm_new_path) == 0);
   assert(svc.SetBookmark("added", "ftp://h.invalid/y").ok());
   expect_file(bm_saved_path, "the good copy\n");
   assert(!exists(bm_new_path));
   assert(unlink(bm_saved_path) == 0 && unlink(bm_path) == 0);
}

static int no_hard_links(const char *, const char *)
{
   errno = EPERM;
   return -1;
}

// Some file systems have no hard links.
static void test_a_leftover_copy_without_hard_links()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   put_file(bm_path, "kept\tftp://h.invalid/x\n");
   mark_changed(bm_path);
   put_file(bm_new_path, "the good copy\n");
   Bookmark::link_file = no_hard_links;
   assert(svc.SetBookmark("added", "ftp://h.invalid/y").ok());
   assert(!exists(bm_new_path));
   expect_file(bm_saved_path, "the good copy\n");

   put_file(bm_new_path, "a later copy\n");
   expect_changes_refused(svc);
   expect_file(bm_saved_path, "the good copy\n");
   Bookmark::link_file = link;
   assert(unlink(bm_new_path) == 0 && unlink(bm_saved_path) == 0 && unlink(bm_path) == 0);
}

// The copy is on the disk before the file is touched, and an interrupted call
// is repeated.
static void test_the_copy_is_on_the_disk_first()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   ApiBookmarkEntry e;

   const char *const old = "kept\tftp://h.invalid/x\n";
   put_file(bm_path, old);
   mark_changed(bm_path);
   assert(svc.GetBookmark("kept", &e).ok());
   set_probes(true);

   untouched = old;
   copy_error = EIO;
   const ApiStatus st = svc.SetBookmark("added", "ftp://h.invalid/y");
   if(st.code != LFTP_API_ERR_INTERNAL) {
      (void)fprintf(stderr, "a copy which is not on the disk gave code %d\n", st.code);
      abort();
   }
   assert(!strstr(st.message, "damaged"));
   assert(probe_copies == 1 && probe_writes == 0);
   expect_file(bm_path, old);
   assert(!exists(bm_new_path));
   assert(lftp_bookmarks.KeyValueDB::Lookup("added") == 0);

   FILE *to = 0;
   int saved = -1;
   xstring printed;
   capture_begin(&to, &saved);
   const int added = lftp_bookmarks.Add("typed", "ftp://h.invalid/t");
   capture_end(to, saved, printed);
   assert(added == EIO && strstr(printed, "writing failed") != 0 && !strstr(printed, "damaged"));
   expect_file(bm_path, old);
   assert(!exists(bm_new_path));

   // a file system which has no such thing is no failure
   static const int none[] = { EINVAL, ENOTSUP };
   for(size_t i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
      untouched = old;
      copy_error = none[i];
      assert(svc.SetBookmark("added", "ftp://h.invalid/y").ok());
      untouched = 0;
      assert(svc.DeleteBookmark("added").ok());
      expect_file(bm_path, old);
   }

   copy_error = 0;
   copy_interrupts = sync_interrupts = 2;
   const ApiStatus again = svc.SetBookmark("added", "ftp://h.invalid/y");
   if(!again.ok()) {
      (void)fprintf(stderr, "an interrupted call gave code %d\n", again.code);
      abort();
   }
   assert(copy_interrupts == 0 && sync_interrupts == 0);
   assert(!exists(bm_new_path));

   set_probes(false);
   assert(unlink(bm_path) == 0);
}

// The new text is shorter and written over the old one, but the file cannot be
// cut to its length (a sealed memory file, Linux only).
static void test_a_rewrite_which_stops_half_way()
{
#if defined(__linux__) && defined(F_SEAL_SHRINK)
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   const char *const old = "gone\tftp://h.invalid/g\nkept\tftp://h.invalid/x\n";
   int fd = memfd_create("bookmarks", MFD_ALLOW_SEALING);
   assert(fd >= 0);
   assert(write(fd, old, strlen(old)) == static_cast<ssize_t>(strlen(old)));
   assert(fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) == 0);
   xstring link;
   link.setf("/proc/self/fd/%d", fd);
   assert(symlink(link, bm_path) == 0);
   mark_changed(bm_path);

   expect_damaged(svc.DeleteBookmark("gone"), LFTP_API_ERR_POLICY_DENIED);   // EPERM
   expect_file(bm_new_path, "kept\tftp://h.invalid/x\n");
   assert(lftp_bookmarks.KeyValueDB::Lookup("gone") != 0);
   close(fd);
   assert(unlink(bm_path) == 0 && unlink(bm_new_path) == 0);
#endif
}

static void put_bytes(const char *path, const char *text, size_t len)
{
   FILE *f = fopen(path, "w");
   assert(f != 0);
   assert(fwrite(text, 1, len, f) == len);
   assert(fclose(f) == 0);
}

// A line which gives a name and no value ends nothing: what follows is read,
// and the line itself is written back, after the bookmarks.
static void test_a_line_without_a_value_is_kept()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   ApiBookmarkEntry e;

#define A "a\tftp://h.invalid/a\n"
#define C "c\tftp://h.invalid/c\n"
#define D "d\tftp://h.invalid/d\n"
#define Z "z\tftp://h.invalid/z\n"
   put_file(bm_path, A "b\n" C D);
   mark_changed(bm_path);
   assert(svc.SetBookmark("z", "ftp://h.invalid/z").ok());
   expect_file(bm_path, A C D Z "b\n");
   mark_changed(bm_path);
   assert(svc.DeleteBookmark("z").ok());
   expect_file(bm_path, A C D "b\n");
   mark_changed(bm_path);
   xarray_p<ApiBookmarkEntry> &list = scratch_bm_list();
   assert(svc.ListBookmarks(list).ok() && list.count() == 3);
   assert(svc.GetBookmark("b", &e).code == LFTP_API_ERR_NOT_FOUND);

   // the command line, and its list shows the bookmarks alone
   put_file(bm_path, A "b\n" C D);
   mark_changed(bm_path);
   assert(lftp_bookmarks.Add("z", "ftp://h.invalid/z") == 0);
   expect_file(bm_path, A C D Z "b\n");
   mark_changed(bm_path);
   assert(lftp_bookmarks.Remove("z") == 0);
   assert(lftp_bookmarks.UserSave() == 0);
   expect_file(bm_path, A C D "b\n");
   assert(lftp_bookmarks.UserLoad() == 0 && lftp_bookmarks.Count() == 3);
   xstring_ca shown(lftp_bookmarks.Format());
   assert(!strcmp(shown, A C D));

   // blanks behind the name, the last line with no end, and a file of one line
   static const char *const files[][2] = {
      { A "  b \t \n" C, A C Z "  b \t \n" },
      { A "b", A Z "b\n" },
      { "b\n", Z "b\n" },
      { "b", Z "b\n" },
      { A "b\n\ne\t\nb\n" C, A C Z "b\ne\t\nb\n" },
   };
   for(size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
      put_file(bm_path, files[i][0]);
      mark_changed(bm_path);
      assert(svc.SetBookmark("z", "ftp://h.invalid/z").ok());
      expect_file(bm_path, files[i][1]);
   }

   // bytes of zero, as a damaged file has them, cut nothing off
   static const char zeros[] = A "\0\0\nb\n" C;
   put_bytes(bm_path, zeros, sizeof(zeros) - 1);
   mark_changed(bm_path);
   assert(svc.SetBookmark("z", "ftp://h.invalid/z").ok());
   static const char kept[] = A C Z "\0\0\nb\n";
   xstring got;
   get_file(bm_path, got);
   assert(got.length() == sizeof(kept) - 1 && !memcmp(got.get(), kept, sizeof(kept) - 1));

   // a file without such a line is written as before
   put_file(bm_path, A C);
   mark_changed(bm_path);
   assert(svc.SetBookmark("z", "ftp://h.invalid/z").ok());
   expect_file(bm_path, A C Z);
   mark_changed(bm_path);
   assert(svc.DeleteBookmark("z").ok());
   expect_file(bm_path, A C);
#undef A
#undef C
#undef D
#undef Z
   assert(unlink(bm_path) == 0);
   (void)unlink(bm_saved_path);
}

static void set_mtime(const char *path, time_t when)
{
   struct utimbuf t;
   t.actime = t.modtime = when;
   assert(utime(path, &t) == 0);
}

#define ENTRY_A "a\tftp://h.invalid/a\n"
#define ENTRY_B "b\tftp://h.invalid/b\n"
#define ENTRY_C "c\tftp://h.invalid/c\n"

// Another process can change the file within the second in which it was read
// here, so a change reads it in any case.
static void test_a_change_reads_what_another_wrote()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   xarray_p<ApiBookmarkEntry> &list = scratch_bm_list();

   // another bookmark of the same size under the same time
   put_file(bm_path, ENTRY_A);
   set_mtime(bm_path, 500000);
   assert(svc.ListBookmarks(list).ok() && list.count() == 1);
   put_file(bm_path, ENTRY_B);
   set_mtime(bm_path, 500000);
   assert(svc.SetBookmark("c", "ftp://h.invalid/c").ok());
   expect_file(bm_path, ENTRY_B ENTRY_C);

   // one more bookmark under the same time, a change by the command line
   put_file(bm_path, ENTRY_A);
   set_mtime(bm_path, 500001);
   assert(lftp_bookmarks.UserLoad() == 0);
   put_file(bm_path, ENTRY_A ENTRY_B);
   set_mtime(bm_path, 500001);
   assert(lftp_bookmarks.Add("c", "ftp://h.invalid/c") == 0);
   expect_file(bm_path, ENTRY_A ENTRY_B ENTRY_C);
   assert(unlink(bm_path) == 0);
}

static void test_a_read_sees_another_size()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   xarray_p<ApiBookmarkEntry> &list = scratch_bm_list();

   put_file(bm_path, ENTRY_A);
   set_mtime(bm_path, 500002);
   assert(svc.ListBookmarks(list).ok() && list.count() == 1);
   put_file(bm_path, ENTRY_A ENTRY_B);
   set_mtime(bm_path, 500002);
   assert(svc.ListBookmarks(list).ok() && list.count() == 2);
   assert(unlink(bm_path) == 0);
}

// Where the file system and struct stat have nanoseconds.
static void test_a_read_sees_another_part_of_a_second()
{
#if defined HAVE_STRUCT_STAT_ST_ATIM_TV_NSEC || defined HAVE_STRUCT_STAT_ST_ATIMESPEC_TV_NSEC
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   ApiBookmarkEntry e;

   struct timespec times[2];
   times[0].tv_sec = times[1].tv_sec = 500003;
   times[0].tv_nsec = times[1].tv_nsec = 100000000;
   put_file(bm_path, ENTRY_A);
   assert(utimensat(AT_FDCWD, bm_path, times, 0) == 0);
   struct stat before, after;
   assert(stat(bm_path, &before) == 0);
   assert(svc.GetBookmark("a", &e).ok());
   put_file(bm_path, ENTRY_B);
   times[0].tv_nsec = times[1].tv_nsec = 600000000;
   assert(utimensat(AT_FDCWD, bm_path, times, 0) == 0);
   assert(stat(bm_path, &after) == 0);
#ifdef HAVE_STRUCT_STAT_ST_ATIM_TV_NSEC
   const bool told_apart = before.st_mtim.tv_nsec != after.st_mtim.tv_nsec;
#else
   const bool told_apart = before.st_mtimespec.tv_nsec != after.st_mtimespec.tv_nsec;
#endif
   if(told_apart)
      assert(svc.GetBookmark("b", &e).ok());
   else
      (void)printf("no nanoseconds here, left out\n");
   assert(unlink(bm_path) == 0);
#endif
}

// As a process leaves it which is killed between link() and unlink().
static void test_one_copy_under_two_names()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);

   put_file(bm_path, ENTRY_A);
   mark_changed(bm_path);
   put_file(bm_new_path, "the good copy\n");
   if(link(bm_new_path, bm_saved_path) == 0) {
      const ApiStatus st = svc.SetBookmark("b", "ftp://h.invalid/b");
      if(!st.ok()) {
         (void)fprintf(stderr, "one copy under two names stops a change: %s\n", st.message.get());
         abort();
      }
      assert(!exists(bm_new_path));
      expect_file(bm_saved_path, "the good copy\n");
      expect_file(bm_path, ENTRY_A ENTRY_B);
      assert(unlink(bm_saved_path) == 0);
   } else {
      assert(unlink(bm_new_path) == 0);
   }
   assert(unlink(bm_path) == 0);
}

// A location of blanks is an empty one: a line with no value would be no
// bookmark, and every further "add" would leave one more.
static void test_a_location_of_blanks_is_an_empty_one()
{
   static const char *const blanks[] = { " ", "  \t ", "", " \n" };
   for(size_t i = 0; i < sizeof(blanks) / sizeof(blanks[0]); i++) {
      put_file(bm_path, ENTRY_A);
      mark_changed(bm_path);
      assert(lftp_bookmarks.Add("x", blanks[i]) == 0);
      expect_file(bm_path, ENTRY_A "x\t\"\"\n");
      assert(lftp_bookmarks.Add("x", blanks[i]) == 0);
      expect_file(bm_path, ENTRY_A "x\t\"\"\n");
   }
   assert(unlink(bm_path) == 0);
}

// A hand-made file can hold a URL with a login where the name belongs.
static void test_a_login_in_a_name_is_masked()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   xarray_p<ApiBookmarkEntry> &list = scratch_bm_list();

   put_file(bm_path,
      "ftp://u:secretpw@h.invalid/\tmy server\n"
      "x=ftp://u:secretpw@h.invalid/\tmy server\n"
      "me@example:2\tftp://h.invalid/m\n"
      "ftp://h.invalid/plain\tftp://h.invalid/p\n");
   mark_changed(bm_path);
   assert(svc.ListBookmarks(list).ok() && list.count() == 4);
   for(int i = 0; i < list.count(); i++) {
      if(strstr(list[i]->name, "secretpw")) {
         (void)fprintf(stderr, "a name shows a password\n");
         abort();
      }
   }
   assert(find_bm(list, "ftp://u:***@h.invalid/") != 0);
   assert(find_bm(list, "me@example:2") != 0);
   assert(find_bm(list, "ftp://h.invalid/plain") != 0);
   assert(unlink(bm_path) == 0);
}

// The history of working directories is read by the same code.
static void test_history_reads_on_after_a_line_without_a_value()
{
   xstring path;
   path.setf("%s/cwd_history", getenv("LFTP_HOME"));
   put_file(path, "ftp://a.invalid\t1:/one\nlone\nftp://h.invalid\t1:/two\n");
   SMTaskRef<FileAccess> session(FileAccess::New("ftp", "h.invalid"));
   assert(session != 0);
   History history;
   const char *dir = history.Lookup(session);
   assert(dir != 0 && !strcmp(dir, "/two"));
   assert(unlink(path) == 0);
}

#undef ENTRY_A
#undef ENTRY_B
#undef ENTRY_C

static void test_bookmark_and_alias_limits()
{
   ApiPolicy policy;
   policy.Seal();
   BookmarkAliasCacheService svc(policy);
   ApiBookmarkEntry e;
   ApiAliasEntry a;
   assert(ResMgr::Set("bmk:auto-sync", 0, "no") == 0);
   lftp_bookmarks.Empty();

   xstring name, long_name, url, long_url, value, long_value;
   long_name.set("");
   for(int i = 0; i < 4097; i++)
      long_name.append('n');
   name.nset(long_name, 4096);
   url.set("ftp://h.invalid/");
   while(url.length() < 4096)
      url.append('p');
   long_url.set(url);
   long_url.append('p');
   value.set("echo ");
   while(value.length() < 4096)
      value.append('v');
   long_value.set(value);
   long_value.append('v');

   assert(svc.SetBookmark(name, url).ok());
   assert(svc.GetBookmark(name, &e).ok());
   assert(svc.DeleteBookmark(name).ok());
   assert(svc.SetBookmark(long_name, "ftp://h.invalid/").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.GetBookmark(long_name, &e).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.DeleteBookmark(long_name).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetBookmark("u", long_url).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetAlias(name, value).ok());
   assert(svc.GetAlias(name, &a).ok());
   assert(svc.DeleteAlias(name).ok());
   assert(svc.SetAlias(long_name, "echo x").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.GetAlias(long_name, &a).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.DeleteAlias(long_name).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.SetAlias("v", long_value).code == LFTP_API_ERR_INVALID_ARGUMENT);
   // what the command line made can be removed, however long its name is
   lftp_bookmarks.KeyValueDB::Add(long_name, "ftp://h.invalid/");
   assert(svc.DeleteBookmark(long_name).ok());
   Alias::Add(long_name, "echo x");
   assert(svc.DeleteAlias(long_name).ok());

   for(int i = 0; i < 999; i++) {
      name.setf("n%04d", i);
      lftp_bookmarks.KeyValueDB::Add(name, "ftp://h.invalid/");
      Alias::Add(name, "echo x");
   }
   assert(svc.SetBookmark("last", "ftp://h.invalid/").ok());
   assert(svc.SetAlias("last", "echo x").ok());
   assert(svc.SetBookmark("over", "ftp://h.invalid/").code == LFTP_API_ERR_RATE_LIMITED);
   assert(svc.SetAlias("over", "echo x").code == LFTP_API_ERR_RATE_LIMITED);
   assert(svc.SetBookmark("last", "ftp://h.invalid/new").ok());
   assert(svc.SetAlias("last", "echo y").ok());

   // more than that, made by the command line, can be read and shortened
   lftp_bookmarks.KeyValueDB::Add("extra", "ftp://h.invalid/");
   Alias::Add("extra", "echo x");
   xarray_p<ApiBookmarkEntry> &list = scratch_bm_list();
   assert(svc.ListBookmarks(list).ok() && list.count() == 1001);
   assert(svc.SetBookmark("extra", "ftp://h.invalid/new").ok());
   assert(svc.SetAlias("extra", "echo y").ok());
   assert(svc.DeleteBookmark("extra").ok());
   assert(svc.DeleteAlias("extra").ok());
   assert(svc.SetBookmark("over", "ftp://h.invalid/").code == LFTP_API_ERR_RATE_LIMITED);
   assert(svc.DeleteBookmark("last").ok());
   assert(svc.DeleteAlias("last").ok());
   assert(svc.SetBookmark("over", "ftp://h.invalid/").ok());
   assert(svc.SetAlias("over", "echo x").ok());

   lftp_bookmarks.Empty();
   Alias::Del("over");
   for(int i = 0; i < 999; i++) {
      name.setf("n%04d", i);
      Alias::Del(name);
   }
}

int main(int argc, char **argv)
{
   static char fallback_prog[] = "api-bookmarks-cache";
   program_name = argc > 0 ? argv[0] : fallback_prog;

   // The bookmark file has its place from the start of the program on: run
   // again with a private one.
   if(argc < 2) {
      char tmpl[] = "/tmp/lftp-api-home-XXXXXX";
      assert(mkdtemp(tmpl) != 0 && setenv("LFTP_HOME", tmpl, 1) == 0);
      pid_t pid = fork();
      assert(pid >= 0);
      if(pid == 0) {
         char arg[] = "run";
         char *args[] = { program_name, arg, 0 };
         execvp(program_name, args);
         _exit(127);
      }
      wait_ok(pid);
      static const char *const left[] = { "bookmarks", "bookmarks.new", "bookmarks.saved" };
      for(size_t i = 0; i < sizeof(left) / sizeof(left[0]); i++) {
         xstring path;
         path.setf("%s/%s", tmpl, left[i]);
         (void)unlink(path);
      }
      (void)rmdir(tmpl);
      return 0;
   }
   assert(getenv("LFTP_HOME") != 0);
   bm_path.setf("%s/bookmarks", getenv("LFTP_HOME"));
   bm_new_path.setf("%s.new", bm_path.get());
   bm_saved_path.setf("%s.saved", bm_path.get());
   assert(!strcmp(lftp_bookmarks.GetFilePath(), bm_path));

   FileAccess::ClassInit();
   assert(ResMgr::Set("bmk:auto-sync", 0, "no") == 0);

   test_bookmark_crud_and_password_hygiene();
   test_bookmark_injection_recursion_and_confinement_guards();
   test_alias_redaction();
   test_alias_crud_policy_and_redaction();
   test_fix1_bookmark_cases();
   test_fix2_hosts_and_aliases();
   test_lscache_status_flush_and_atomic_config();
   test_alias_set_refuses_bookmark_and_slot_proxy_values();
   test_alias_set_destination_directory_requires_absolute_path();
   test_bookmark_and_alias_limits();

   // from here on the file is in use
   assert(ResMgr::Set("bmk:auto-sync", 0, "yes") == 0);
   test_locked_bookmark_file_is_a_conflict();
   test_a_failed_write_keeps_file_and_memory();
   test_a_full_disk_keeps_file_and_memory();
   test_a_file_which_cannot_grow_stays_as_it_was();
   test_no_lock_stays_after_a_read();
   test_the_write_lock_is_held_during_a_change();
   test_a_rewrite_which_is_not_on_the_disk();
   test_a_leftover_copy_is_kept();
   test_two_failed_rewrites_keep_both_copies();
   test_a_partial_copy_does_not_replace_a_good_one();
   test_a_leftover_copy_without_hard_links();
   test_the_copy_is_on_the_disk_first();
   test_a_rewrite_which_stops_half_way();
   test_a_line_without_a_value_is_kept();
   test_a_change_reads_what_another_wrote();
   test_a_read_sees_another_size();
   test_a_read_sees_another_part_of_a_second();
   test_one_copy_under_two_names();
   test_a_location_of_blanks_is_an_empty_one();
   test_a_login_in_a_name_is_masked();
   test_history_reads_on_after_a_line_without_a_value();

   SMTask::CollectGarbage();
   return 0;
}
