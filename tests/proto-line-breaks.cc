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

// FTP and FISH send one command per line. Every operation on something with a
// line break fails with "name contains a line break" before anything is sent,
// and the session stays usable; only an information request leaves such a name
// out and asks about the others. Each entry point of both protocols is driven
// here, FTP against the mock server of the API tests and FISH against a real
// shell; lftp-line-breaks covers what the command line reaches.

#include <config.h>
#include <signal.h>
#include <sys/time.h>
#include <unistd.h>
#include "api-mock-ftp.h"
#include "FileAccess.h"
#include "FileSet.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "buffer.h"
#include "log.h"
#include "private-home.h"

static int failures;
static const char *case_name = "";

#define CHECK(cond) \
   do { \
      if(!(cond)) { \
         fprintf(stderr, "FAIL: %s: line %d: %s\n", case_name, __LINE__, #cond); \
         failures++; \
      } \
   } while(0)

static const char REFUSED[] = "name contains a line break";

enum op_t {
   CHDIR, LIST, LONG_LIST, MP_LIST, RETRIEVE, STORE, MKDIR, MKDIR_PARENTS, RMDIR, REMOVE,
   RENAME_FROM, RENAME_TO, LINK_FROM, LINK_TO, SYMLINK_TEXT, SYMLINK_NAME, CHMOD, CWD_OF_OPERATION,
   OP_COUNT
};

static const char *const op_names[OP_COUNT] = {
   "cd", "list", "long list", "mlsd", "retrieve", "store", "mkdir", "mkdir -p", "rmdir", "remove",
   "rename from", "rename to", "link from", "link to", "symlink text", "symlink name", "chmod",
   "cwd of an operation"
};

static double now()
{
   struct timeval tv;
   gettimeofday(&tv, 0);
   return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6;
}

static void step(MockFtpServer *srv)
{
   if(srv)
      srv->Step();
   SMTask::Schedule();
   usleep(200);
}

// Runs what is open on `fa` to its end; 0, or the error code.
static int drive(FileAccess *fa, MockFtpServer *srv)
{
   const int mode = fa->OpenMode();
   const bool reads = mode == FA::RETRIEVE || mode == FA::LIST || mode == FA::LONG_LIST
                      || mode == FA::MP_LIST || mode == FA::QUOTE_CMD;
   Buffer buf;
   bool written = false;
   const double deadline = now() + 10;
   while(now() < deadline) {
      step(srv);
      int res;
      if(reads) {
         res = fa->Read(&buf, 0x1000);
         if(res > 0) {
            buf.SpaceAdd(res);
            continue;
         }
      } else if(mode == FA::STORE) {
         if(!written) {
            res = fa->Write("abc", 3);
            if(res >= 0) {
               written = res > 0;
               continue;
            }
         } else {
            res = fa->StoreStatus();
         }
      } else {
         res = fa->Done();
      }
      if(res != FA::DO_AGAIN && res != FA::IN_PROGRESS)
         return res;
   }
   return FA::IN_PROGRESS;
}

// Starts the operation `op` with `bad` as its name.
static void start(FileAccess *fa, op_t op, const char *bad)
{
   switch(op) {
   case CHDIR: fa->Chdir(bad); break;
   case LIST: fa->Open(bad, FA::LIST); break;
   case LONG_LIST: fa->Open(bad, FA::LONG_LIST); break;
   case MP_LIST: fa->Open(bad, FA::MP_LIST); break;
   case RETRIEVE: fa->Open(bad, FA::RETRIEVE); break;
   case STORE: fa->SetSize(3); fa->Open(bad, FA::STORE); break;
   case MKDIR: fa->Mkdir(bad); break;
   case MKDIR_PARENTS: fa->Mkdir(xstring::cat(bad, "/sub", (const char *)0), true); break;
   case RMDIR: fa->RemoveDir(bad); break;
   case REMOVE: fa->Remove(bad); break;
   case RENAME_FROM: fa->Rename(bad, "moved"); break;
   case RENAME_TO: fa->Rename("keep", bad); break;
   case LINK_FROM: fa->Link(bad, "linked"); break;
   case LINK_TO: fa->Link("keep", bad); break;
   case SYMLINK_TEXT: fa->Symlink(bad, "linked"); break;
   case SYMLINK_NAME: fa->Symlink("keep", bad); break;
   case CHMOD: fa->Chmod(bad, 0600); break;
   case CWD_OF_OPERATION:
      fa->SetCwd(FileAccess::Path(bad));
      fa->Remove("keep");
      break;
   case OP_COUNT: break;
   }
}

static void check_refused(FileAccess *fa, int res)
{
   const char *text = res < 0 ? fa->StrError(res) : "";
   CHECK(res < 0 && res != FA::DO_AGAIN);
   CHECK(strstr(text, REFUSED) != 0);
   // the name, a password among the names, stays out of the message
   CHECK(!strstr(text, "victim") && !strstr(text, "pwn-now"));
}

// --------------------------------------------------------------------------
// The conversion which FISH asks about a name

// iconv() may write a stand-in for a character which the charset lacks, and say
// so only in what it returns (musl does; glibc fails).
static void test_convert()
{
#ifdef HAVE_ICONV
   case_name = "convert";
   xstring res;
   CHECK(DataRecoder::Convert("UTF-8", "ISO-8859-1", "a\xc3\xa9", 3, res) == 1);
   CHECK(res.eq("a\xe9"));
   CHECK(DataRecoder::Convert("UTF-8", "ISO-8859-1", "a\xf0\x9f\x98\x80", 5, res) == 0);
#endif
}

// --------------------------------------------------------------------------
// FTP

static void ftp_tree(MockFtpServer &srv)
{
   srv.tree.AddFile("/home/alice/victim", "sentinel");
   srv.tree.AddFile("/home/alice/x", "wrong file");
   srv.tree.AddFile("/home/alice/keep", "plain");
   srv.tree.AddFile("/home/alice/good", "good");
}

static void ftp_untouched(const MockFtpServer &cs)
{
   MockFtpServer &srv = const_cast<MockFtpServer &>(cs);
   CHECK(!srv.Saw("victim"));
   CHECK(srv.tree.Has("/home/alice/victim"));
   CHECK(srv.tree.Has("/home/alice/x"));
   CHECK(srv.tree.Has("/home/alice/keep"));
   const MockNode *n = srv.tree.Find("/home/alice/keep");
   CHECK(n && n->mode == 0644);
}

static FileAccess *ftp_session(const MockFtpServer &srv, const char *user, const char *pass)
{
   xstring port;
   port.setf("%d", srv.Port());
   FileAccess *fa = FileAccess::New("ftp", "127.0.0.1", port);
   fa->Login(user, pass);
   return fa;
}

static void test_ftp_operation(op_t op, const char *bad)
{
   xstring title;
   title.setf("ftp %s%s", op_names[op], strchr(bad, '\n') ? "" : " (CR)");
   case_name = title;
   MockFtpServer srv;
   ftp_tree(srv);
   SMTaskRef<FileAccess> fa(ftp_session(srv, "alice", "goodpass"));
   start(fa.get_non_const(), op, bad);
   check_refused(fa.get_non_const(), drive(fa.get_non_const(), &srv));
   ftp_untouched(srv);

   fa->Close();
   if(op == CWD_OF_OPERATION)
      fa->Chdir("/home/alice", false);
   fa->Remove("good");
   CHECK(drive(fa.get_non_const(), &srv) == FA::OK);
   CHECK(!srv.tree.Has("/home/alice/good"));
   fa->Close();
   ftp_untouched(srv);
}

// A URL keeps the path as it was written: "%0A" there is sent as a line break.
static void test_ftp_url_path(bool of_cwd)
{
   case_name = of_cwd ? "ftp URL of the cwd" : "ftp URL of the file";
   MockFtpServer srv;
   ftp_tree(srv);
   SMTaskRef<FileAccess> fa(ftp_session(srv, "alice", "goodpass"));
   xstring url;
   url.setf("ftp://127.0.0.1:%d/x%%0ADELE%%20victim", srv.Port());
   if(of_cwd) {
      fa->SetCwd(FileAccess::Path("/home/alice", false, url));
      fa->Remove("keep");
   } else {
      fa->Open("x", FA::RETRIEVE);
      fa->SetFileURL(url);
   }
   check_refused(fa.get_non_const(), drive(fa.get_non_const(), &srv));
   ftp_untouched(srv);
   fa->Close();
}

// Nothing is sent to a server that lftp cannot log in to without sending a
// line break: the connection is not even made.
static void check_no_login(const char *title, FileAccess *s, MockFtpServer &srv)
{
   case_name = title;
   SMTaskRef<FileAccess> fa(s);
   fa->Remove("keep");
   const int res = drive(s, &srv);
   check_refused(s, res);
   CHECK(res >= 0 || !strstr(s->StrError(res), "goodpass"));
   CHECK(srv.accepted == 0);
   ftp_untouched(srv);
   fa->Close();
}

static void test_ftp_login()
{
   {
      MockFtpServer srv;
      ftp_tree(srv);
      check_no_login("ftp user", ftp_session(srv, "alice\nDELE victim", "goodpass"), srv);
   }
   {
      MockFtpServer srv;
      ftp_tree(srv);
      check_no_login("ftp password", ftp_session(srv, "alice", "goodpass\r\nDELE victim"), srv);
   }
   {
      MockFtpServer srv;
      ftp_tree(srv);
      xstring url;
      url.setf("ftp://alice:goodpass%%0ADELE%%20victim@127.0.0.1:%d/", srv.Port());
      ParsedURL u(url);
      check_no_login("ftp password from a URL", FileAccess::New(&u), srv);
   }
   {
      MockFtpServer srv;
      ftp_tree(srv);
      ResMgr::Set("ftp:acct", "127.0.0.1", "a\nDELE victim");
      check_no_login("ftp account", ftp_session(srv, "alice", "goodpass"), srv);
      ResMgr::Set("ftp:acct", "127.0.0.1", static_cast<const char *>(0));
   }
   {
      MockFtpServer srv;
      ftp_tree(srv);
      ResMgr::Set("ftp:anon-pass", "127.0.0.1", "a\nDELE victim");
      check_no_login("ftp anonymous password", ftp_session(srv, 0, 0), srv);
      ResMgr::Set("ftp:anon-pass", "127.0.0.1", static_cast<const char *>(0));
   }
   {
      MockFtpServer srv;
      ftp_tree(srv);
      xstring proxy;
      proxy.setf("ftp://p:q%%0ADELE%%20victim@127.0.0.1:%d", srv.Port());
      ResMgr::Set("ftp:proxy", "proxied.invalid", proxy);
      FileAccess *fa = FileAccess::New("ftp", "proxied.invalid");
      fa->Login("alice", "goodpass");
      check_no_login("ftp proxy password", fa, srv);
      ResMgr::Set("ftp:proxy", "proxied.invalid", static_cast<const char *>(0));
   }
   {
      MockFtpServer srv;
      ftp_tree(srv);
      xstring proxy;
      proxy.setf("ftp://127.0.0.1:%d", srv.Port());
      ResMgr::Set("ftp:proxy", "h\nDELE victim", proxy);
      FileAccess *fa = FileAccess::New("ftp", "h\nDELE victim");
      fa->Login("alice", "goodpass");
      check_no_login("ftp host name", fa, srv);
      ResMgr::Set("ftp:proxy", "h\nDELE victim", static_cast<const char *>(0));
   }
}

// The send layer refuses a line that holds a line break, whatever it comes from:
// here, settings that no earlier check looks at.
static void test_ftp_send_layer()
{
   {
      case_name = "ftp site-group setting";
      MockFtpServer srv;
      ftp_tree(srv);
      ResMgr::Set("ftp:site-group", "127.0.0.1", "g\nDELE victim");
      SMTaskRef<FileAccess> fa(ftp_session(srv, "alice", "goodpass"));
      fa->Remove("good");
      CHECK(drive(fa.get_non_const(), &srv) == FA::OK);
      ftp_untouched(srv);
      fa->Close();
      ResMgr::Set("ftp:site-group", "127.0.0.1", static_cast<const char *>(0));
   }
   {
      case_name = "ftp list-options setting";
      MockFtpServer srv;
      ftp_tree(srv);
      ResMgr::Set("ftp:list-options", "127.0.0.1", "-a\nDELE victim");
      SMTaskRef<FileAccess> fa(ftp_session(srv, "alice", "goodpass"));
      fa->Open("", FA::LONG_LIST);
      CHECK(drive(fa.get_non_const(), &srv) < 0);
      ftp_untouched(srv);
      fa->Close();
      ResMgr::Set("ftp:list-options", "127.0.0.1", static_cast<const char *>(0));
   }
}

// What the user types after "quote" or "site" is sent as typed, as before. No
// name from a listing can hold a line feed.
static void test_ftp_quote()
{
   case_name = "ftp quote";
   MockFtpServer srv;
   ftp_tree(srv);
   SMTaskRef<FileAccess> fa(ftp_session(srv, "alice", "goodpass"));
   fa->Open("NOOP\nSYST", FA::QUOTE_CMD);
   CHECK(drive(fa.get_non_const(), &srv) == FA::OK);
   const double deadline = now() + 5;
   while(!srv.Saw("SYST") && now() < deadline)
      step(&srv);
   CHECK(srv.Saw(" NOOP\n") && srv.Saw(" SYST\n"));
   fa->Close();
}

// An information request leaves out the names that it cannot send and asks about
// the others. They only read, so a CR that is part of a name is sent (CR NUL).
static void add_info(FileSet &info, const char *name)
{
   FileInfo *fi = new FileInfo(name);
   fi->Need(FileInfo::SIZE | FileInfo::DATE);
   info.Add(fi);
}

static bool answered_about(const FileSet &info, const char *name)
{
   const FileInfo *fi = info.FindByName(name);
   return fi && fi->Has(FileInfo::SIZE) && fi->Has(FileInfo::DATE);
}

static void test_ftp_info(bool cr)
{
   case_name = cr ? "ftp info (CR)" : "ftp info";
   MockFtpServer srv;
   ftp_tree(srv);
   SMTaskRef<FileAccess> fa(ftp_session(srv, "alice", "goodpass"));
   // one before the good names and one between them
   const char *first = cr ? "a\rDELE victim" : "a\nDELE victim";
   const char *between = "h\nDELE victim";
   FileSet info;
   add_info(info, first);
   add_info(info, "good");
   add_info(info, between);
   add_info(info, "keep");
   fa->GetInfoArray(&info);
   CHECK(drive(fa.get_non_const(), &srv) == FA::OK);
   CHECK(answered_about(info, "good") && answered_about(info, "keep"));
   CHECK(!answered_about(info, between));
   CHECK(!srv.Saw("MDTM h") && !srv.Saw("SIZE h") && !srv.Saw("\nDELE"));
   if(cr)
      CHECK(srv.Saw("MDTM a\r") && srv.Saw("SIZE a\r"));
   else
      CHECK(!srv.Saw("victim") && !answered_about(info, first));
   CHECK(srv.tree.Has("/home/alice/victim") && srv.tree.Has("/home/alice/x"));
   fa->Close();
}

// The home directory comes from the server, and it takes the place of "~" after
// the names have been looked at.
enum home_case_t { RELATIVE, TILDE, TILDE_CWD, URL_PATH, HOME_CASES };
static const char *const home_case_names[HOME_CASES] = { "relative name", "~/name", "cwd ~/sub", "URL path" };

static void start_in_home(FileAccess *fa, home_case_t c)
{
   switch(c) {
   case RELATIVE: fa->Remove("good"); break;
   case TILDE: fa->Remove("~/good"); break;
   case TILDE_CWD:
      fa->SetCwd(FileAccess::Path("~/sub"));
      fa->Remove("good");
      break;
   case URL_PATH:
   case HOME_CASES: break;
   }
}

static void test_ftp_home(home_case_t c)
{
   xstring title;
   title.setf("ftp home with a CR, %s", home_case_names[c]);
   case_name = title;
   MockFtpServer srv;
   ftp_tree(srv);
   srv.tree.AddDir("/home/alice/sub");
   srv.tree.AddFile("/home/alice/sub/good", "good");
   srv.pwd_text.set("/evil\rDELE victim");
   SMTaskRef<FileAccess> fa(ftp_session(srv, "alice", "goodpass"));
   if(c == URL_PATH) {
      // the home directory goes in front of the path of a URL
      xstring url;
      url.setf("ftp://127.0.0.1:%d/good", srv.Port());
      fa->SetCwd(FileAccess::Path("/home/alice"));
      fa->Open("good", FA::RETRIEVE);
      fa->SetFileURL(url);
   } else {
      start_in_home(fa.get_non_const(), c);
   }
   check_refused(fa.get_non_const(), drive(fa.get_non_const(), &srv));
   CHECK(!srv.Saw("DELE") && !srv.Saw("RETR") && !srv.Saw(" CWD"));
   CHECK(srv.tree.Has("/home/alice/good") && srv.tree.Has("/home/alice/sub/good"));
   ftp_untouched(srv);

   fa->Close();
   fa->Chdir("/home/alice", false);
   fa->Remove("good");
   CHECK(drive(fa.get_non_const(), &srv) == FA::OK);
   CHECK(!srv.tree.Has("/home/alice/good"));
   CHECK(srv.Count(" DELE ") == 1);     // the refused one was never sent
   fa->Close();
}

// Sets `setting` to CP922. A C library may lack it (musl does): lftp has to say
// so then, and the case is left out. glibc has it.
static bool set_cp922(const char *setting, const char *closure)
{
   const char *error = ResMgr::Set(setting, closure, "CP922");
   if(!error)
      return true;
#ifdef __GLIBC__
   CHECK(!error);
#else
   CHECK(strstr(error, "this encoding is not supported") != 0);
   fprintf(stderr, "left out, no charset CP922 here: %s\n", case_name);
#endif
   return false;
}

// Under some charsets other characters are sent as CR or LF bytes: CP922 keeps
// ASCII, and sends U+25D9 as a LF and U+266A as a CR.
static void test_ftp_charset(const char *title, const char *bad)
{
   case_name = title;
   MockFtpServer srv;
   ftp_tree(srv);
   if(!set_cp922("ftp:charset", "127.0.0.1"))
      return;
   SMTaskRef<FileAccess> fa(ftp_session(srv, "alice", "goodpass"));
   fa->Remove(bad);
   check_refused(fa.get_non_const(), drive(fa.get_non_const(), &srv));
   CHECK(!srv.Saw("DELE"));
   ftp_untouched(srv);
   fa->Close();
   fa->Remove("good");
   CHECK(drive(fa.get_non_const(), &srv) == FA::OK);
   CHECK(!srv.tree.Has("/home/alice/good"));
   fa->Close();
   ResMgr::Set("ftp:charset", "127.0.0.1", static_cast<const char *>(0));
}

// --------------------------------------------------------------------------
// FISH, on a real shell that finds "pwn-now" in its PATH

static xstring fish_dir;

static const char *in_fish_dir(const char *name)
{
   static xstring path[4];
   static int i;
   i = (i + 1) % 4;
   path[i].setf("%s/%s", fish_dir.get(), name);
   return path[i];
}

static void put_file(const char *path, const char *content)
{
   FILE *f = fopen(path, "w");
   assert(f != 0);
   assert(fputs(content, f) >= 0);
   assert(fclose(f) == 0);
}

static bool file_is(const char *path, const char *content)
{
   char buf[64];
   FILE *f = fopen(path, "r");
   if(!f)
      return false;
   const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
   fclose(f);
   buf[n] = 0;
   return !strcmp(buf, content);
}

static void shell(const char *command)
{
   const int res = system(command);
   assert(res == 0);
}

static void fish_setup()
{
   char tmpl[] = "/tmp/lftp-line-breaks.XXXXXX";
   assert(mkdtemp(tmpl) != 0);
   fish_dir.set(tmpl);
   assert(mkdir(in_fish_dir("bin"), 0700) == 0);
   xstring text;
   text.setf("#!/bin/sh\n: > '%s/pwned'\n", tmpl);
   put_file(in_fish_dir("bin/pwn-now"), text);
   text.setf("#!/bin/sh\necho FISH:\ncd '%s/root' || exit 1\nPATH='%s/bin':$PATH\nexec /bin/sh\n", tmpl, tmpl);
   put_file(in_fish_dir("server"), text);
   assert(chmod(in_fish_dir("bin/pwn-now"), 0700) == 0);
   assert(chmod(in_fish_dir("server"), 0700) == 0);
   ResMgr::Set("fish:connect-program", 0, in_fish_dir("server"));
}

static void fish_fresh()
{
   xstring cmd;
   cmd.setf("rm -rf '%s/root' '%s/pwned' && mkdir '%s/root'", fish_dir.get(), fish_dir.get(), fish_dir.get());
   shell(cmd);
   put_file(in_fish_dir("root/xkeep"), "sentinel");
   put_file(in_fish_dir("root/keep"), "plain");
   put_file(in_fish_dir("root/good"), "good");
   assert(chmod(in_fish_dir("root/xkeep"), 0644) == 0);
}

static void fish_untouched()
{
   CHECK(access(in_fish_dir("pwned"), F_OK) != 0);   // no command ran
   CHECK(file_is(in_fish_dir("root/xkeep"), "sentinel"));
   CHECK(file_is(in_fish_dir("root/keep"), "plain"));
   struct stat st;
   CHECK(stat(in_fish_dir("root/xkeep"), &st) == 0 && (st.st_mode & 07777) == 0644);
}

static void test_fish_operation(op_t op, const char *bad)
{
   xstring title;
   title.setf("fish %s%s%s", op_names[op], strchr(bad, '\n') ? "" : " (CR)", strstr(bad, "keep") ? " (joined)" : "");
   case_name = title;
   fish_fresh();
   SMTaskRef<FileAccess> fa(FileAccess::New("fish", "localhost"));
   // a user of its own: no case takes over the shell that another one left
   static int sessions;
   xstring user;
   user.setf("u%d", sessions++);
   fa->Login(user, "x");
   start(fa.get_non_const(), op, bad);
   check_refused(fa.get_non_const(), drive(fa.get_non_const(), 0));
   fish_untouched();

   fa->Close();
   if(op == CWD_OF_OPERATION)
      fa->Chdir("~", false);
   fa->Remove("good");
   CHECK(drive(fa.get_non_const(), 0) == FA::OK);
   CHECK(access(in_fish_dir("root/good"), F_OK) != 0);
   fa->Close();
   fish_untouched();
}

static void test_fish_info(const char *bad)
{
   case_name = strchr(bad, '\n') ? "fish info" : "fish info (CR)";
   fish_fresh();
   SMTaskRef<FileAccess> fa(FileAccess::New("fish", "localhost"));
   fa->Login(strchr(bad, '\n') ? "info" : "info-cr", "x");
   FileSet info;
   add_info(info, bad);          // "a..." is before the good names, "h..." between them
   add_info(info, "good");
   add_info(info, "h\npwn-now");
   add_info(info, "keep");
   fa->GetInfoArray(&info);
   CHECK(drive(fa.get_non_const(), 0) == FA::OK);
   CHECK(answered_about(info, "good") && answered_about(info, "keep"));
   CHECK(!answered_about(info, bad) && !answered_about(info, "h\npwn-now"));
   fa->Close();
   fish_untouched();
}

// A server whose home directory holds a line break: "pwd" answers it, and it
// takes the place of "~" in what is sent afterwards.
static void test_fish_home(const char *home, const char *user, home_case_t c)
{
   xstring title;
   title.setf("fish home with %s, %s", strchr(home, '\n') ? "a LF" : "a CR", home_case_names[c]);
   case_name = title;
   fish_fresh();
   xstring dir;
   dir.setf("%s/root/%s", fish_dir.get(), home);
   assert(mkdir(dir, 0700) == 0);
   assert(mkdir(xstring::cat(dir.get(), "/sub", (const char *)0), 0700) == 0);
   xstring good, sub_good;
   good.setf("%s/good", dir.get());
   sub_good.setf("%s/sub/good", dir.get());
   put_file(good, "good");
   put_file(sub_good, "good");
   xstring text;
   text.setf("#!/bin/sh\necho FISH:\ncd '%s' || exit 1\nPATH='%s/bin':$PATH\nexec /bin/sh\n",
             dir.get(), fish_dir.get());
   put_file(in_fish_dir("server-home"), text);
   assert(chmod(in_fish_dir("server-home"), 0700) == 0);
   ResMgr::Set("fish:connect-program", 0, in_fish_dir("server-home"));

   SMTaskRef<FileAccess> fa(FileAccess::New("fish", "localhost"));
   xstring login;
   login.setf("%s%d", user, static_cast<int>(c));
   fa->Login(login, "x");
   start_in_home(fa.get_non_const(), c);
   check_refused(fa.get_non_const(), drive(fa.get_non_const(), 0));
   CHECK(file_is(good, "good") && file_is(sub_good, "good"));
   fish_untouched();

   fa->Close();
   fa->Chdir(in_fish_dir("root"), false);
   fa->Remove("good");
   CHECK(drive(fa.get_non_const(), 0) == FA::OK);
   CHECK(access(in_fish_dir("root/good"), F_OK) != 0);
   CHECK(file_is(good, "good") && file_is(sub_good, "good"));   // the refused command was never sent
   fa->Close();
   fish_untouched();
   ResMgr::Set("fish:connect-program", 0, in_fish_dir("server"));
}

static void test_fish_charset(const char *title, const char *bad)
{
   case_name = title;
   fish_fresh();
   if(!set_cp922("fish:charset", "localhost"))
      return;
   SMTaskRef<FileAccess> fa(FileAccess::New("fish", "localhost"));
   fa->Login(title, "x");
   fa->Remove(bad);
   check_refused(fa.get_non_const(), drive(fa.get_non_const(), 0));
   fish_untouched();
   fa->Close();
   fa->Remove("good");
   CHECK(drive(fa.get_non_const(), 0) == FA::OK);
   CHECK(access(in_fish_dir("root/good"), F_OK) != 0);
   fa->Close();
   fish_untouched();
   ResMgr::Set("fish:charset", "localhost", static_cast<const char *>(0));
}

int main(int, char **argv)
{
   private_home(argv);
   signal(SIGPIPE, SIG_IGN);
   Log::global = new Log("debug");
   FileAccess::ClassInit();
   ResMgr::Set("net:timeout", 0, "5");
   ResMgr::Set("net:max-retries", 0, "1");
   ResMgr::Set("net:reconnect-interval-base", 0, "1");
   ResMgr::Set("ftp:ssl-allow", 0, "no");
   ResMgr::Set("file:charset", 0, "UTF-8");      // as lftp takes it from the locale

   // "DELE x" is what an FTP server reads first: it removes the wrong file
   static const char *const ftp_bad[] = { "x\nDELE victim", "x\rDELE victim" };
   for(int op = 0; op < OP_COUNT; op++) {
      for(int i = 0; i < 2; i++)
         test_ftp_operation(static_cast<op_t>(op), ftp_bad[i]);
   }
   test_ftp_url_path(false);
   test_ftp_url_path(true);
   test_ftp_login();
   test_ftp_send_layer();
   test_ftp_quote();
   test_ftp_info(false);
   test_ftp_info(true);
   for(int c = 0; c < HOME_CASES; c++)
      test_ftp_home(static_cast<home_case_t>(c));
   test_ftp_charset("ftp charset, LF", "\xe2\x97\x99" "DELE victim");
   test_ftp_charset("ftp charset, CR", "\xe2\x99\xaa" "DELE victim");
   test_convert();

   fish_setup();
   // The second line runs as a command; joined by the shell, "x\nkeep" is "xkeep"
   static const char *const fish_bad[] = { "x\npwn-now", "x\nkeep", "x\rkeep" };
   for(int op = 0; op < OP_COUNT; op++) {
      if(op == MP_LIST)
         continue;               // FISH has no MLSD
      for(int i = 0; i < 3; i++)
         test_fish_operation(static_cast<op_t>(op), fish_bad[i]);
   }
   test_fish_info("a\npwn-now");
   test_fish_info("a\rkeep");
   for(int c = 0; c < URL_PATH; c++) {
      test_fish_home("h\npwn-now #", "lf", static_cast<home_case_t>(c));
      test_fish_home("h\rx", "cr", static_cast<home_case_t>(c));
   }
   test_fish_charset("fish charset, LF", "\xe2\x97\x99pwn-now");
   test_fish_charset("fish charset, CR", "x\xe2\x99\xaakeep");
   xstring cmd;
   cmd.setf("rm -rf '%s'", fish_dir.get());
   shell(cmd);

   if(failures)
      fprintf(stderr, "%d checks failed\n", failures);
   return failures != 0;
}
