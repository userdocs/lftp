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

// A single-threaded non-blocking loopback FTP server over a MockTree, for the
// API tests. It speaks the commands lftp uses to log in, change directories,
// list (PASV and LIST), read (REST, RETR, SIZE, MDTM) and change files (DELE,
// RMD, MKD, RNFR/RNTO, SITE CHMOD, SITE LINK, SITE SYMLINK), and takes a file
// (STOR) if the test sets allow_stor: at the offset of REST, byte by byte as the
// data arrives. It takes PORT too, so two of them can be the ends of an FXP
// copy. A test calls Step() while it drives the scheduler.

#ifndef API_MOCK_FTP_H
#define API_MOCK_FTP_H

#include "api-mock-fs.h"

struct MockClient {
   int fd;
   int ordinal;
   xstring in;
   xstring out;
   xstring user;
   xstring pass;
   xstring cwd;
   bool logged_in;
   bool closing;
   int pasv_fd;          // listening socket of the last PASV
   int data_fd;          // accepted data connection
   bool xfer_pending;    // a transfer was announced with 150 and waits for its data connection
   xstring payload;
   xstring rnfr;
   xstring store_path;   // the file a STOR writes; its data collects in `payload`
   long long rest;
   long long stored;     // the bytes of the current upload
   int port_to = 0;             // the port of the last PORT, connected when a transfer starts
   bool store_hidden = false;   // this upload goes to "hidden" until it is complete
   xstring hidden;
   MockClient()
      : fd(-1), ordinal(0), logged_in(false), closing(false), pasv_fd(-1), data_fd(-1), xfer_pending(false), rest(0),
        stored(0)
   {
   }
};

inline const char *mock_home(const char *user)
{
   if(!strcmp(user, "alice"))
      return "/home/alice";
   if(!strcmp(user, "bob"))
      return "/home/bob";
   if(!strcmp(user, "carol"))
      return "/home/carol";
   if(!strcmp(user, "olga"))
      return "/alice";             // a home in the same spelling as another, but in another case
   return "/srv/ftp";
}

// A path as a client gives it, made absolute. A leading "~" or "~user" is a home directory, as
// vsftpd and proftpd read it: a client that means a directory of that name has to send "./~".
inline void mock_ftp_path(const char *arg, const char *user, const char *cwd, xstring &out)
{
   xstring text;
   text.set(arg);
   if(arg[0] == '~') {
      const size_t n = strcspn(arg + 1, "/");
      xstring name;
      name.nset(arg + 1, static_cast<int>(n));
      const char *home = 0;
      if(n == 0)
         home = mock_home(user);
      else if(!strcmp(name, "alice") || !strcmp(name, "bob") || !strcmp(name, "carol") || !strcmp(name, "olga"))
         home = mock_home(name);
      if(home)
         text.setf("%s%s", home, arg + 1 + n);
   }
   mock_resolve_path(text, cwd, out);
}

inline bool mock_credentials_ok(const char *user, const char *pass)
{
   if(!strcmp(user, "alice"))
      return !strcmp(pass, "goodpass");
   if(!strcmp(user, "bob"))
      return !strcmp(pass, "bobpass");
   if(!strcmp(user, "carol"))
      return !strcmp(pass, "p%0aw");       // literal text, never decoded
   if(!strcmp(user, "olga"))
      return !strcmp(pass, "olgapass");
   return !strcmp(user, "anonymous") || !strcmp(user, "ftp");
}

class MockFtpServer {
   enum { MAX_CLIENTS = 8 };
   int listen_fd;
   int port_number;
   int next_ordinal;
   MockClient clients[MAX_CLIENTS];
   xstring held_line;      // see hold_verb
   int held_ordinal;       // the connection that sent it; 0: none

   MockFtpServer(const MockFtpServer &);
   MockFtpServer &operator=(const MockFtpServer &);

   void Reply(MockClient &c, const char *text)
   {
      c.out.append(text);
      c.out.append("\r\n");
   }
   // A refusal; with echo_password the text names the login, as some servers do.
   void Refuse(MockClient &c, const char *text)
   {
      xstring msg;
      if(echo_password)
         msg.setf("550 %s (login %s:%s)", text, c.user.get(), c.pass.get());
      else
         msg.setf("550 %s", text);
      Reply(c, msg);
   }
   void CloseData(MockClient &c)
   {
      if(c.data_fd >= 0)
         close(c.data_fd);
      c.data_fd = -1;
      if(c.pasv_fd >= 0)
         close(c.pasv_fd);
      c.pasv_fd = -1;
      c.port_to = 0;
      c.xfer_pending = false;
      c.payload.set("");
      c.store_path.set("");
      c.store_hidden = false;
      c.hidden.set("");
   }
   void Drop(MockClient &c)
   {
      CloseData(c);
      if(c.fd >= 0)
         close(c.fd);
      c.fd = -1;
      c.in.set("");
      c.out.set("");
   }
   void Accept()
   {
      for(;;) {
         int fd = accept(listen_fd, 0, 0);
         if(fd < 0)
            return;
         if(fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
            close(fd);
            continue;
         }
         MockClient *slot = 0;
         for(int i = 0; i < MAX_CLIENTS; i++) {
            if(clients[i].fd < 0) {
               slot = &clients[i];
               break;
            }
         }
         if(!slot) {
            close(fd);
            continue;
         }
         if(max_clients > 0 && OpenClients() >= max_clients) {
            static const char full[] = "421 Too many connections\r\n";
            ssize_t ignored = write(fd, full, sizeof(full) - 1);
            (void)ignored;
            close(fd);
            refused++;
            continue;
         }
         slot->fd = fd;
         slot->ordinal = ++next_ordinal;
         slot->user.set("");
         slot->pass.set("");
         slot->cwd.set("/");
         slot->logged_in = false;
         slot->closing = false;
         slot->rest = 0;
         accepted++;
         Reply(*slot, "220 mock ftp ready");
      }
   }
   // One `ls -l` line.
   static void ListLine(const MockNode *n, xstring &out)
   {
      char kind = n->kind == MockNode::DIR_NODE ? 'd' : n->kind == MockNode::LINK_NODE ? 'l'
                  : n->kind == MockNode::SPECIAL_NODE ? n->special : '-';
      char perm[10];
      static const char bits[] = "rwxrwxrwx";
      for(int i = 0; i < 9; i++)
         perm[i] = (n->mode & (0400u >> i)) ? bits[i] : '-';
      perm[9] = 0;
      time_t t = static_cast<time_t>(n->mtime);
      struct tm tmv;
      gmtime_r(&t, &tmv);
      char date[32];
      strftime(date, sizeof(date), "%b %e  %Y", &tmv);
      long long size = n->kind == MockNode::DIR_NODE ? 4096 : static_cast<long long>(n->content.length());
      out.setf("%c%s   1 owner    group    %8lld %s %s", kind, perm, size, date, n->name.get());
      if(n->kind == MockNode::LINK_NODE)
         out.appendf(" -> %s", n->content.get());
      out.append("\r\n");
   }
   // The text of a LIST: a directory's entries, or the one entry of a file.
   bool ListText(const char *arg, const char *user, const char *cwd, xstring &out)
   {
      while(*arg == '-') {                // options such as -a
         arg += strcspn(arg, " ");
         arg += strspn(arg, " ");
      }
      xstring path;
      mock_ftp_path(*arg ? arg : ".", user, cwd, path);
      const MockNode *n = tree.Find(path);
      if(!n)
         return false;
      if(n->IsDir() && deny_path.length() > 0 && !strcmp(path.get(), deny_path.get()))
         return false;
      if(n->IsDir() && deny_dir_list)
         return false;               // refused with 550, as a server that does not let this user list
      out.set("");
      if(!n->IsDir()) {
         ListLine(n, out);
         return true;
      }
      xarray<MockNode *> kids;
      tree.Children(path, kids);
      for(int i = 0; i < kids.count(); i++) {
         if(kids[i]->hidden)
            continue;               // a file that exists but that LIST does not show
         xstring line;
         if(names_only.length() > 0 && !strcmp(path.get(), names_only.get()))
            line.vset(kids[i]->name.get(), "\r\n", NULL);
         else
            ListLine(kids[i], line);
         out.append(line);
      }
      return true;
   }
   // The text of an MLSD of the directory `path`; a raw entry is in it with its name as it is.
   bool MlsdText(const char *path, xstring &out)
   {
      if(!tree.IsDir(path))
         return false;
      out.set("");
      xarray<MockNode *> kids;
      tree.Children(path, kids);
      for(int i = 0; i < kids.count(); i++) {
         const MockNode *n = kids[i];
         if(n->hidden)
            continue;
         const char *type = n->kind == MockNode::DIR_NODE    ? "dir"
                            : n->kind == MockNode::LINK_NODE ? "OS.unix=symlink"
                                                             : "file";
         out.appendf("type=%s;size=%d;modify=20200101000000;UNIX.mode=0%o; %s\r\n", type,
                     static_cast<int>(n->content.length()), n->mode, n->name.get());
      }
      return true;
   }
   // The text of an NLST: the names alone, as a server sends them.
   bool NameText(const char *path, xstring &out)
   {
      if(!tree.IsDir(path))
         return false;
      out.set("");
      xarray<MockNode *> kids;
      tree.Children(path, kids);
      for(int i = 0; i < kids.count(); i++) {
         if(!kids[i]->hidden)
            out.appendf("%s\r\n", kids[i]->name.get());
      }
      return true;
   }
   void Pasv(MockClient &c)
   {
      CloseData(c);
      int port = 0;
      c.pasv_fd = mock_listen_any(&port);     // not a site; thousands of them would use up the ports
      xstring msg;
      msg.setf("227 Entering Passive Mode (127,0,0,1,%d,%d)", port / 256, port % 256);
      Reply(c, msg);
   }
   // Announces a transfer; the data goes out when the data connection is there.
   bool StartTransfer(MockClient &c, const xstring &data)
   {
      if(c.pasv_fd < 0 && c.data_fd < 0 && c.port_to == 0) {
         Reply(c, "425 Use PASV first");
         return false;
      }
      if(c.port_to != 0 && !ConnectData(c)) {
         Reply(c, "425 cannot connect");
         return false;
      }
      c.payload.set(data);
      c.xfer_pending = true;
      Reply(c, "150 Opening data connection");
      return true;
   }
   void Line(MockClient &c, const char *line)
   {
      while(static_cast<unsigned char>(*line) >= 0xf0)
         line++;                // the Telnet bytes before "ABOR", as servers skip them
      xstring entry;
      entry.setf("c%d %s\n", c.ordinal, line);
      log.append(entry);
      if(on_line)
         on_line(*this, line);
      if(hold_verb.length() > 0 && !strncasecmp(line, hold_verb.get(), hold_verb.length())) {
         held_line.set(line);   // answered when Release() is called
         held_ordinal = c.ordinal;
         return;
      }
      Handle(c, line);
   }
   void Handle(MockClient &c, const char *line)
   {
      if(stall_verb.length() > 0 && !strncasecmp(line, stall_verb.get(), stall_verb.length()))
         return;                // read, and never answered

      const char *arg = strchr(line, ' ');
      arg = arg ? arg + 1 : "";
      if(reject_pass && !c.logged_in && strncasecmp(line, "USER ", 5) && strncasecmp(line, "PASS ", 5)
         && strncasecmp(line, "QUIT", 4)) {
         Reply(c, "530 Please login with USER and PASS");
         return;
      }
      if(!strncasecmp(line, "USER ", 5)) {
         c.user.set(arg);
         c.logged_in = false;
         Reply(c, "331 password required");
      } else if(!strncasecmp(line, "PASS ", 5)) {
         c.pass.set(arg);
         if(stall_pass)
            return;
         const char *user = c.user.get() ? c.user.get() : "";
         if(!strcmp(user, "dave")) {
            xstring msg;
            msg.setf("530 Login incorrect: %s is not valid for dave", arg);
            Reply(c, msg);
         } else if(!strcmp(user, "frank") || !strcmp(user, "gina")) {
            // frank echoes the password raw, gina percent-encoded, both next to URLs
            // that carry somebody else's password, some right after a delimiter
            xstring pw;
            pw.set(!strcmp(user, "gina") ? url::encode(arg, URL_PASS_UNSAFE).get() : arg);
            xstring msg;
            msg.setf("530 Login incorrect: [%s] see ftp://bob:hunter2@h/x and http://zed:hunter3@h2/"
                     " or (ftp://yan:hunter4@h4/) =http://xi:hunter5@h5/", pw.get());
            Reply(c, msg);
         } else if(!strcmp(user, "iris")) {
            // the URL follows a percent-encoded space, as in the encoded form of " ftp"
            xstring pw;
            pw.set(url::encode(arg, URL_PASS_UNSAFE).get());
            xstring msg;
            msg.setf("530 Login incorrect: see%%20ftp://bob:hunter2@h/x and [%s]", pw.get());
            Reply(c, msg);
         } else if(!reject_pass && mock_credentials_ok(user, arg)) {
            c.logged_in = true;
            c.cwd.set(mock_home(user));
            Reply(c, "230 logged in");
         } else {
            xstring msg;
            msg.setf("530 Login incorrect for ftp://%s:%s@127.0.0.1", user, arg);
            Reply(c, msg);
         }
      } else if(!strncasecmp(line, "PWD", 3)) {
         if(!c.logged_in) {
            Reply(c, "530 Please login with USER and PASS");
            return;
         }
         if(no_pwd) {
            Reply(c, "502 PWD is not implemented");
            return;
         }
         xstring msg;
         msg.setf("257 \"%s\" is the current directory", pwd_text.length() > 0 ? pwd_text.get() : c.cwd.get());
         Reply(c, msg);
      } else if(!strncasecmp(line, "CWD", 3) && (line[3] == 0 || line[3] == ' ')) {
         // lftp walks into a directory one component at a time, relative to the cwd;
         // a bare CWD means the home directory
         xstring target;
         mock_ftp_path(line[3] == 0 ? mock_home(c.user.get()) : arg, c.user.get(), c.cwd.get(), target);
         tree.Follow(target, target);   // a link to a directory is entered, as servers do
         if(c.logged_in && tree.IsDir(target.get()) && !(deny_cwd.length() > 0 && target.eq(deny_cwd))) {
            c.cwd.set(target.get());
            Reply(c, "250 directory changed");
         } else {
            Refuse(c, "No such directory");
         }
      } else if(!strncasecmp(line, "QUIT", 4)) {
         quits++;
         Reply(c, "221 Bye");
         c.closing = true;
      } else if(!strncasecmp(line, "TYPE ", 5)) {
         Reply(c, "200 type set");
      } else if(!strncasecmp(line, "SYST", 4)) {
         Reply(c, "215 UNIX Type: L8");
      } else if(c.logged_in && refuse_pasv && !strncasecmp(line, "PASV", 4)) {
         Reply(c, "500 PASV not allowed");
      } else if(c.logged_in && refuse_port && !strncasecmp(line, "PORT ", 5)) {
         Reply(c, "500 PORT not allowed");
      } else if(c.logged_in && !strncasecmp(line, "PASV", 4)) {
         Pasv(c);
      } else if(mlsd && !strncasecmp(line, "FEAT", 4)) {
         Reply(c, "211-Features:\r\n MLST type*;size*;modify*;UNIX.mode*;\r\n211 End");
      } else if(c.logged_in && mlsd && !strncasecmp(line, "OPTS MLST", 9)) {
         Reply(c, "200 done");
      } else if(c.logged_in && mlsd && !strncasecmp(line, "MLSD", 4)) {
         xstring path, text;
         mock_ftp_path(line[4] == ' ' ? line + 5 : ".", c.user.get(), c.cwd.get(), path);
         if(!MlsdText(path, text))
            Refuse(c, "No such directory");
         else
            (void)StartTransfer(c, text);
      } else if(c.logged_in && nlst_names && !strncasecmp(line, "NLST", 4)) {
         xstring path, text;
         mock_ftp_path(line[4] == ' ' ? line + 5 : ".", c.user.get(), c.cwd.get(), path);
         if(!NameText(path, text))
            Refuse(c, "No such directory");
         else
            (void)StartTransfer(c, text);
      } else if(c.logged_in && (!strncasecmp(line, "LIST", 4) || !strncasecmp(line, "NLST", 4))) {
         xstring text;
         if(!ListText(line[4] == ' ' ? line + 5 : "", c.user.get(), c.cwd.get(), text))
            Refuse(c, "No such file or directory");
         else
            (void)StartTransfer(c, text);
      } else if(c.logged_in && refuse_rest && !strncasecmp(line, "REST ", 5)) {
         c.rest = 0;
         Reply(c, rest_refusal.length() > 0 ? rest_refusal.get() : "501 REST refused");
      } else if(c.logged_in && !strncasecmp(line, "REST ", 5)) {
         c.rest = ignore_rest ? 0 : atoll(arg);
         Reply(c, "350 restarting");
      } else if(c.logged_in && !strncasecmp(line, "PORT ", 5)) {
         Port(c, arg);
      } else if(c.logged_in && !strncasecmp(line, "RETR ", 5)) {
         xstring path;
         mock_ftp_path(arg, c.user.get(), c.cwd.get(), path);
         if(follow_parents)
            tree.FollowParent(path, path);
         const MockNode *n = tree.Find(path);
         if(!n || n->IsDir() || n->kind == MockNode::SPECIAL_NODE) {
            Refuse(c, "No such file");
         } else {
            xstring data;
            size_t off = static_cast<size_t>(c.rest);
            if(off > n->content.length())
               off = n->content.length();
            data.nset(n->content.get() + off, static_cast<int>(n->content.length() - off));
            c.rest = 0;
            (void)StartTransfer(c, data);
         }
      } else if(c.logged_in && allow_stor && !strncasecmp(line, "STOR ", 5)) {
         xstring path;
         mock_ftp_path(arg, c.user.get(), c.cwd.get(), path);
         tree.Follow(path, path);   // a link is written through, as servers do
         const long long at = c.rest;
         c.rest = 0;
         if(tree.IsDir(path))
            Refuse(c, "is a directory");
         else if(at > 0 && stor_after_rest.length() > 0)
            Reply(c, stor_after_rest);
         else if(drop_at_stor) {
            drop_at_stor = false;
            Drop(c);
         } else {
            if(no_150 && (c.pasv_fd >= 0 || c.data_fd >= 0)) {
               no_150 = false;   // taken without a word
               c.payload.set("");
               c.xfer_pending = true;
            } else if(!StartTransfer(c, xstring::get_tmp("")))
               return;
            c.store_path.set(path);
            c.stored = 0;
            int stores = 0;
            for(int i = 0; i < MAX_CLIENTS; i++)
               stores += (clients[i].fd >= 0 && clients[i].store_path.length() > 0);
            if(stores > max_stores)
               max_stores = stores;
            // the file is opened: what lies before the offset stays
            MockNode *n = tree.Find(path);
            if(!n)
               n = tree.AddFile(path);
            const size_t keep = static_cast<size_t>(at > 0 ? at : 0);
            c.store_hidden = hidden_store;
            if(hidden_store)
               c.hidden.nset(n->content.get(), static_cast<int>(keep < n->content.length() ? keep : n->content.length()));
            xstring &to = hidden_store ? c.hidden : n->content;
            if(to.length() > keep)
               to.truncate(keep);
            while(to.length() < keep)
               to.append('\0');
         }
      } else if(c.logged_in && no_size && !strncasecmp(line, "SIZE ", 5)) {
         Reply(c, "550 SIZE not allowed");
      } else if(c.logged_in && !strncasecmp(line, "SIZE ", 5)) {
         xstring path;
         mock_ftp_path(arg, c.user.get(), c.cwd.get(), path);
         if(follow_parents)
            tree.FollowParent(path, path);
         const MockNode *n = tree.Find(path);
         if(!n || n->IsDir() || n->kind == MockNode::SPECIAL_NODE) {
            Refuse(c, "not a plain file");
         } else {
            xstring msg;
            msg.setf("213 %d", static_cast<int>(n->content.length()));
            Reply(c, msg);
         }
      } else if(c.logged_in && !strncasecmp(line, "MDTM ", 5)) {
         xstring path;
         mock_ftp_path(arg, c.user.get(), c.cwd.get(), path);
         if(follow_parents)
            tree.FollowParent(path, path);
         const MockNode *n = tree.Find(path);
         if(no_mdtm) {
            Reply(c, "502 MDTM is not implemented");
         } else if(!n || n->IsDir() || n->kind == MockNode::SPECIAL_NODE) {
            Refuse(c, "not a plain file");
         } else {
            time_t t = static_cast<time_t>(n->mtime);
            struct tm tmv;
            gmtime_r(&t, &tmv);
            char stamp[32];
            strftime(stamp, sizeof(stamp), "%Y%m%d%H%M%S", &tmv);
            xstring msg;
            msg.setf("213 %s", stamp);
            Reply(c, msg);
         }
      } else if(c.logged_in && !strncasecmp(line, "DELE ", 5)) {
         xstring path;
         mock_ftp_path(arg, c.user.get(), c.cwd.get(), path);
         if(follow_parents)
            tree.FollowParent(path, path);
         const MockNode *n = tree.Find(path);
         if(!deny_dele && n && !n->IsDir() && tree.Remove(path))
            Reply(c, "250 deleted");
         else
            Refuse(c, "cannot delete");
      } else if(c.logged_in && !strncasecmp(line, "RMD ", 4)) {
         xstring path;
         mock_ftp_path(arg, c.user.get(), c.cwd.get(), path);
         if(follow_parents)
            tree.FollowParent(path, path);
         xarray<MockNode *> kids;
         if(tree.IsDir(path) && tree.Children(path, kids) == 0 && tree.Remove(path))
            Reply(c, "250 removed");
         else
            Refuse(c, "cannot remove");
      } else if(c.logged_in && !strncasecmp(line, "MKD ", 4)) {
         xstring path;
         mock_ftp_path(arg, c.user.get(), c.cwd.get(), path);
         if(tree.Has(path)) {
            Refuse(c, "exists");
         } else {
            tree.AddDir(path);
            Reply(c, "257 created");
         }
      } else if(c.logged_in && !strncasecmp(line, "RNFR ", 5)) {
         mock_ftp_path(arg, c.user.get(), c.cwd.get(), c.rnfr);
         tree.FollowParent(c.rnfr, c.rnfr);
         if(tree.Has(c.rnfr))
            Reply(c, "350 ready for RNTO");
         else
            Refuse(c, "no such file");
      } else if(c.logged_in && !strncasecmp(line, "RNTO ", 5)) {
         xstring to;
         mock_ftp_path(arg, c.user.get(), c.cwd.get(), to);
         tree.FollowParent(to, to);
         if(c.rnfr.length() > 0 && tree.Rename(c.rnfr, to))
            Reply(c, "250 renamed");
         else
            Refuse(c, "cannot rename");
         c.rnfr.set("");
      } else if(c.logged_in && !strncasecmp(line, "SITE CHMOD ", 11)) {
         char *end = 0;
         unsigned long mode = strtoul(arg + 6, &end, 8);
         xstring path;
         mock_ftp_path(end && *end ? end + 1 : "", c.user.get(), c.cwd.get(), path);
         if(chmod_follows)
            tree.Follow(path, path);
         MockNode *n = tree.Find(path);
         if(n) {
            n->mode = static_cast<unsigned>(mode & 07777);
            Reply(c, "200 mode changed");
         } else {
            Refuse(c, "no such file");
         }
      } else if(c.logged_in && (!strncasecmp(line, "SITE SYMLINK ", 13) || !strncasecmp(line, "SITE LINK ", 10))) {
         const bool sym = !strncasecmp(line, "SITE SYMLINK ", 13);
         const char *rest = line + (sym ? 13 : 10);
         const char *sp = strchr(rest, ' ');
         if(!sp) {
            Refuse(c, "usage");
            return;
         }
         xstring target, name, path;
         target.nset(rest, static_cast<int>(sp - rest));
         mock_ftp_path(sp + 1, c.user.get(), c.cwd.get(), name);
         if(tree.Has(name)) {
            Refuse(c, "exists");
            return;
         }
         if(sym) {
            tree.AddLink(name, target);
         } else {
            mock_ftp_path(target, c.user.get(), c.cwd.get(), path);
            const MockNode *src = tree.Find(path);
            if(!src || src->IsDir()) {
               Refuse(c, "no such file");
               return;
            }
            tree.AddFile(name, src->content.get(), src->mode);
         }
         Reply(c, "200 link created");
      } else if(c.logged_in && !strncasecmp(line, "ABOR", 4)) {
         if(c.xfer_pending)
            Reply(c, "426 transfer aborted");
         CloseData(c);
         Reply(c, "226 aborted");
      } else {
         Reply(c, "502 command not implemented");
      }
   }
   void Serve(MockClient &c)
   {
      if(!mock_recv_all(c.fd, c.in)) {
         if(!c.closing)
            eofs++;
         Drop(c);
         return;
      }
      for(;;) {
         if(hold_in_order && held_ordinal == c.ordinal)
            return;          // the lines after the held one wait with it
         // lftp sends a CR in a name as CR NUL: look for the end of the line
         // past any NUL (a line that holds one is cut at it when it is used)
         const char *start = c.in.get();
         const char *nl = start ? static_cast<const char *>(memchr(start, '\n', c.in.length())) : 0;
         if(!nl)
            break;
         size_t len = static_cast<size_t>(nl - start);
         xstring line;
         line.nset(start, static_cast<int>(len));
         line.chomp('\r');
         c.in.set_substr(0, len + 1, "");
         Line(c, line.get() ? line.get() : "");
         if(c.fd < 0)
            return;
      }
   }
   // PORT h1,h2,h3,h4,p1,p2: the data connection is made to that port of this
   // host, and as servers do it only when a transfer starts.
   void Port(MockClient &c, const char *arg)
   {
      int h[4], p[2];
      CloseData(c);
      if(sscanf(arg, "%d,%d,%d,%d,%d,%d", &h[0], &h[1], &h[2], &h[3], &p[0], &p[1]) != 6) {
         Reply(c, "501 bad PORT");
         return;
      }
      c.port_to = p[0] * 256 + p[1];
      Reply(c, "200 PORT done");
   }
   bool ConnectData(MockClient &c)
   {
      int fd = socket(AF_INET, SOCK_STREAM, 0);
      struct sockaddr_in sa;
      memset(&sa, 0, sizeof(sa));
      sa.sin_family = AF_INET;
      sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      sa.sin_port = htons(static_cast<uint16_t>(c.port_to));
      c.port_to = 0;
      // (on loopback the listener takes it at once)
      if(fd < 0 || connect(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa)) != 0
         || fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
         if(fd >= 0)
            close(fd);
         return false;
      }
      c.data_fd = fd;
      return true;
   }
   // Accepts the data connection and sends what a transfer announced.
   void ServeData(MockClient &c)
   {
      if(c.pasv_fd >= 0 && c.data_fd < 0) {
         int d = accept(c.pasv_fd, 0, 0);
         if(d >= 0) {
            if(fcntl(d, F_SETFL, O_NONBLOCK) != 0) {
               close(d);
            } else {
               c.data_fd = d;
               close(c.pasv_fd);
               c.pasv_fd = -1;
            }
         }
      }
      if(c.xfer_pending && c.data_fd >= 0 && drop_data) {
         Drop(c);                   // the server dies in the middle of a listing
         return;
      }
      if(!c.xfer_pending || c.data_fd < 0 || stall_data)
         return;
      if(c.store_path.length() > 0) {
         // Nothing past the point of the drop is read: the client cannot get
         // further ahead of it than the buffers of the sockets.
         const bool more = drop_store_after >= 0
                           ? mock_recv_all(c.data_fd, c.payload, static_cast<size_t>(drop_store_after - c.stored))
                           : mock_recv_all(c.data_fd, c.payload);
         size_t n = c.payload.length();
         const bool drop = drop_store_after >= 0 && c.stored + static_cast<long long>(n) >= drop_store_after;
         if(drop)
            n = static_cast<size_t>(drop_store_after - c.stored);
         MockNode *node = tree.Find(c.store_path);
         if(node && n > 0)
            (c.store_hidden ? c.hidden : node->content).append(c.payload.get(), n);
         c.stored += static_cast<long long>(n);
         c.payload.set("");
         if(drop && drop_wait_ms > 0) {
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            const long long ms = t.tv_sec * 1000LL + t.tv_nsec / 1000000;
            if(drop_at_ms == 0)
               drop_at_ms = ms + drop_wait_ms;
            if(ms < drop_at_ms)
               return;
         }
         if(drop) {
            drops++;
            if(!drop_every_store)
               drop_store_after = -1;
            refuse_rest = refuse_rest || refuse_rest_after_drop;
            no_size = no_size || no_size_after_drop;
            Drop(c);
            return;
         }
         if(more)
            return;
         if(node && c.store_hidden)
            node->content.nset(c.hidden.get(), static_cast<int>(c.hidden.length()));
         CloseData(c);
         Reply(c, "226 Transfer complete");
         return;
      }
      if(!mock_send_some(c.data_fd, c.payload)) {
         CloseData(c);
         Reply(c, "426 connection closed");
         return;
      }
      if(c.payload.length() == 0) {
         CloseData(c);
         Reply(c, "226 Transfer complete");
      }
   }
   void Flush(MockClient &c)
   {
      if(c.fd >= 0 && !mock_send_some(c.fd, c.out)) {
         Drop(c);
         return;
      }
      if(c.fd >= 0 && c.closing && c.out.length() == 0)
         Drop(c);
   }

public:
   MockTree tree;
   xstring log;
   int accepted;
   int quits;
   int eofs;
   bool stall_pass;
   bool stall_data;        // the data connection is accepted, but no data is sent and no 226 follows
   bool echo_password;     // refusals (550) name the login, password included
   bool drop_data;         // both connections are closed as soon as the data connection is there
   bool no_pwd;            // PWD is not implemented: the home directory cannot be learned
   bool no_mdtm;           // MDTM is not implemented
   bool deny_dir_list;     // LIST of a directory is refused (550); the entry of a file is still given
   xstring deny_path;      // LIST of this one directory is refused
   xstring deny_cwd;       // CWD to this one directory is refused
   void (*on_line)(MockFtpServer &, const char *);   // told of each command before it is answered
   xstring names_only;     // LIST of this one directory gives names and no types
   xstring pwd_text;       // what PWD answers instead of the working directory
   xstring stall_verb;     // a command that starts like this is never answered
   xstring hold_verb;      // a command that starts like this waits for Release()
   bool reject_pass;       // no password is accepted any more
   bool hold_in_order;     // with hold_verb: nothing later on that connection is answered first
   int max_clients;        // further connections are refused with 421; 0: no limit
   int refused;            // how many were
   bool allow_stor;        // STOR is taken; without it, "502"
   bool chmod_follows;     // SITE CHMOD of a link changes what it points to, as servers do
   bool deny_dele;         // DELE is refused
   bool mlsd;              // FEAT names MLST, and MLSD is answered
   bool nlst_names;        // NLST gives names alone (else it gives what LIST gives)
   int max_stores = 0;     // the most files which were being written at once
   bool follow_parents;    // RETR, SIZE, MDTM, DELE and RMD go through linked directories, as servers do
   // Restarted transfers
   bool refuse_rest = false;            // REST is refused
   xstring rest_refusal;                // with this instead of "501 REST refused"
   bool ignore_rest = false;            // REST is accepted, and the transfer starts at 0
   xstring stor_after_rest;             // the reply to a STOR after a REST above 0; nothing is written
   long long drop_store_after = -1;     // once: every connection of an upload closes after this many bytes
   int drop_wait_ms = 0;                // so long before they close nothing more is read
   long long drop_at_ms = 0;
   bool refuse_rest_after_drop = false; // and REST is refused from then on
   bool no_size = false;                // SIZE is refused
   bool no_size_after_drop = false;     // from the drop on
   bool drop_every_store = false;       // drop_store_after is not used up
   int drops = 0;                       // how often it happened
   bool hidden_store = false;           // an upload is shown only when it is complete
   bool drop_at_stor = false;           // once: the connection closes at STOR, the file is untouched
   bool no_150 = false;                 // once: STOR is taken without the preliminary reply
   bool refuse_port = false;            // PORT is refused
   bool refuse_pasv = false;            // PASV is refused

   MockFtpServer()
      : listen_fd(-1), port_number(0), next_ordinal(0), accepted(0), quits(0), eofs(0), stall_pass(false),
        stall_data(false), echo_password(false), drop_data(false), no_pwd(false), no_mdtm(false),
        deny_dir_list(false)
   {
      held_ordinal = 0;
      hold_in_order = false;
      reject_pass = false;
      max_clients = 0;
      refused = 0;
      allow_stor = false;
      chmod_follows = false;
      deny_dele = false;
      mlsd = false;
      nlst_names = false;
      follow_parents = false;
      on_line = 0;
      log.set("");
      g_mock_log = &log;
      listen_fd = mock_listen(&port_number);
      static const char *const dirs[] = {
         "/home", "/home/alice", "/home/alice/pub", "/home/alice/pub/releases", "/home/bob", "/home/carol",
         "/srv", "/srv/ftp"
      };
      for(size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
         tree.AddDir(dirs[i]);
   }
   ~MockFtpServer()
   {
      g_mock_log = 0;
      for(int i = 0; i < MAX_CLIENTS; i++)
         Drop(clients[i]);
      if(listen_fd >= 0)
         close(listen_fd);
   }
   int Port() const { return port_number; }
   // Answers the command that hold_verb kept (if its connection is still there)
   // and stops holding.
   void Release()
   {
      hold_verb.set("");
      for(int i = 0; i < MAX_CLIENTS; i++) {
         if(clients[i].fd >= 0 && held_ordinal != 0 && clients[i].ordinal == held_ordinal)
            Handle(clients[i], held_line.get());
      }
      held_ordinal = 0;
   }
   // The server loses every connection.
   void DropAll()
   {
      for(int i = 0; i < MAX_CLIENTS; i++)
         Drop(clients[i]);
   }
   void Step()
   {
      Accept();
      for(int i = 0; i < MAX_CLIENTS; i++) {
         if(clients[i].fd >= 0)
            Serve(clients[i]);
         if(clients[i].fd >= 0)
            ServeData(clients[i]);
         if(clients[i].fd >= 0)
            Flush(clients[i]);
      }
   }
   int OpenClients() const
   {
      int n = 0;
      for(int i = 0; i < MAX_CLIENTS; i++) {
         if(clients[i].fd >= 0)
            n++;
      }
      return n;
   }
   bool Saw(const char *needle) const { return strstr(log.get() ? log.get() : "", needle) != 0; }
   int Count(const char *needle) const
   {
      int n = 0;
      const char *p = log.get() ? log.get() : "";
      while((p = strstr(p, needle)) != 0) {
         n++;
         p += strlen(needle);
      }
      return n;
   }
};

#endif // API_MOCK_FTP_H
