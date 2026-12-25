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

// Offline servers for the API tests: an in-memory tree (MockTree), an HTTP
// server on it (MockHttpServer) and an SFTP server on stdin and stdout
// (mock_sftp_main). The FTP server is in api-mock-ftp.h. All of them are
// single-threaded and never block: a test calls Step() while it drives the
// scheduler. Every server records the raw requests it receives in `log`.

#ifndef API_MOCK_FS_H
#define API_MOCK_FS_H

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include "Ref.h"
#include "url.h"
#include "xarray.h"
#include "xstring.h"

// Shown by CHECK_EQ when a live test fails: the log of the newest server.
static const xstring *g_mock_log = 0;

static const long long MOCK_MTIME = 1577836800;   // 2020-01-01 00:00:00 UTC

// n bytes with NUL, CR and LF among them, the same in every test and mock.
inline void mock_pattern(xstring &out, size_t n)
{
   static const char head[] = { 'a', 0, 'b', '\r', '\n', 'c', '\r', 0, '\n' };
   out.set("");
   out.get_space(n);   // filled in place: appending byte by byte is quadratic under a sanitizer
   char *b = out.get_non_const();
   for(size_t i = 0; i < n; i++)
      b[i] = i < sizeof(head) ? head[i] : static_cast<char>((i * 131 + i / 7) & 0xFF);
   out.set_length(n);
}

// One entry of a MockTree. A raw entry is listed under `dir` with exactly the
// name given, whatever it contains; it has no children.
struct MockNode {
   enum kind_t { FILE_NODE, DIR_NODE, LINK_NODE, SPECIAL_NODE };
   kind_t kind;
   xstring_c dir;       // "" for the root, else the absolute parent path
   xstring_c name;      // "" for the root
   xstring content;     // file bytes, or the target of a link
   unsigned mode;       // permission bits only
   long long mtime;
   bool hidden;         // left out of HTTP index pages
   bool noslash;        // a directory that HTTP index pages list as a plain name, without the "/"
   bool unindexed;      // left out of HTTP index pages only: PROPFIND shows it
   char special;        // SPECIAL_NODE: the letter of `ls -l`: 'p' FIFO, 's' socket, 'c', 'b' device
   bool no_target;      // a link that HTTP index pages show as one without its target (Netscape proxy form)
   MockNode() : kind(FILE_NODE), mode(0644), mtime(MOCK_MTIME), hidden(false), noslash(false), unindexed(false),
                special(0), no_target(false)
   {
      content.set("");
   }
   void Path(xstring &out) const
   {
      if(!dir.get() || !dir.get()[0])
         out.set("/");
      else if(!strcmp(dir.get(), "/"))
         out.setf("/%s", name.get());
      else
         out.setf("%s/%s", dir.get(), name.get());
   }
   bool IsDir() const { return kind == DIR_NODE; }
};

inline void mock_resolve_path(const char *arg, const char *cwd, xstring &out);

class MockTree {
   RefArray<MockNode> nodes;
   xstring_c loop_path;   // a directory that contains itself (AddLoop); "" when there is none
   MockNode loop_node;    // its one child: the same directory again

   MockTree(const MockTree &);
   MockTree &operator=(const MockTree &);

   // Parent and last component of an absolute path without trailing slash.
   static void Split(const char *path, xstring &dir, xstring &name)
   {
      const char *slash = strrchr(path, '/');
      assert(slash != 0);
      name.set(slash + 1);
      if(slash == path)
         dir.set("/");
      else
         dir.nset(path, static_cast<int>(slash - path));
   }
   void MakeParents(const char *dir)
   {
      if(!dir[0] || !strcmp(dir, "/") || Find(dir))
         return;
      xstring up, name;
      Split(dir, up, name);
      MakeParents(up);
      AddDir(dir);
   }
   MockNode *Add(MockNode::kind_t kind, const char *path)
   {
      xstring dir, name;
      Split(path, dir, name);
      MakeParents(dir);
      MockNode *n = new MockNode;
      n->kind = kind;
      n->dir.set(dir.get());
      n->name.set(name.get());
      nodes.append(n);
      return n;
   }

public:
   MockTree()
   {
      MockNode *root = new MockNode;
      root->kind = MockNode::DIR_NODE;
      root->mode = 0755;
      nodes.append(root);
   }
   // The parent directories are created as needed.
   void AddDir(const char *path, unsigned mode = 0755)
   {
      if(!strcmp(path, "/") || Find(path))
         return;
      Add(MockNode::DIR_NODE, path)->mode = mode;
   }
   MockNode *AddFile(const char *path, const char *content = "", unsigned mode = 0644)
   {
      MockNode *n = Add(MockNode::FILE_NODE, path);
      n->content.set(content);
      n->mode = mode;
      return n;
   }
   MockNode *AddLink(const char *path, const char *target)
   {
      MockNode *n = Add(MockNode::LINK_NODE, path);
      n->content.set(target);
      n->mode = 0777;
      return n;
   }
   // A FIFO, a socket or a device (see MockNode::special).
   MockNode *AddSpecial(const char *path, char letter)
   {
      MockNode *n = Add(MockNode::SPECIAL_NODE, path);
      n->special = letter;
      return n;
   }
   // A file listed under `dir` with exactly this name ("../evil", "a\nDELE x").
   MockNode *AddRaw(const char *dir, const char *name)
   {
      MakeParents(dir);
      MockNode *n = new MockNode;
      n->dir.set(dir);
      n->name.set(name);
      nodes.append(n);
      return n;
   }
   // A directory whose only child is itself: ".../loop/loop/loop" is ".../loop",
   // without end, as on a server with a directory hard link or a bind mount.
   void AddLoop(const char *path)
   {
      AddDir(path);
      xstring dir, name;
      Split(path, dir, name);
      loop_path.set(path);
      loop_node.kind = MockNode::DIR_NODE;
      loop_node.dir.set(path);
      loop_node.name.set(name.get());
      loop_node.mode = 0755;
   }
   // The path with every "loop/loop/..." folded back into the loop directory.
   void Fold(const char *path, xstring &out) const
   {
      out.set(path);
      if(!loop_path.get() || !loop_path.get()[0])
         return;
      xstring prefix;
      prefix.setf("%s/%s", loop_path.get(), loop_node.name.get());
      for(;;) {
         const char *rest = out.get() + prefix.length();
         if(strncmp(out.get(), prefix.get(), prefix.length()) != 0 || (*rest && *rest != '/'))
            return;
         xstring folded;
         folded.setf("%s%s", loop_path.get(), rest);
         out.set(folded.get());
      }
   }
   MockNode *Find(const char *given) const
   {
      if(!given)
         return 0;
      xstring path_text;
      Fold(given, path_text);
      const char *path = path_text.get();
      xstring p;
      for(int i = 0; i < nodes.count(); i++) {
         nodes[i]->Path(p);
         if(!strcmp(p.get(), path))
            return nodes[i].get_non_const();
      }
      return 0;
   }
   // The path with every link on the way, the last component included, replaced by what it
   // points at, as a server follows them.
   void Follow(const char *given, xstring &out) const
   {
      xstring cur;
      cur.set("/");
      const char *p = given;
      while(*p) {
         while(*p == '/')
            p++;
         if(!*p)
            break;
         const char *end = strchr(p, '/');
         const size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
         xstring comp, next;
         comp.nset(p, static_cast<int>(len));
         p += len;
         mock_resolve_path(comp, cur, next);
         for(int hops = 0; hops < 8; hops++) {
            const MockNode *n = Find(next);
            if(!n || n->kind != MockNode::LINK_NODE)
               break;
            xstring up;
            mock_resolve_path(n->content.get(), cur, up);
            next.set(up.get());
         }
         cur.set(next.get());
      }
      out.set(cur.get());
   }
   // The same, but the last component stays: what a change of an entry acts on.
   void FollowParent(const char *path, xstring &out) const
   {
      xstring dir, name, real;
      Split(path, dir, name);
      Follow(dir, real);
      out.set(real);
      if(!out.ends_with("/"))
         out.append('/');
      out.append(name);
   }
   bool Has(const char *path) const { return Find(path) != 0; }
   bool IsDir(const char *path) const
   {
      const MockNode *n = Find(path);
      return n && n->IsDir();
   }
   // The nodes whose parent is `dir`, in insertion order.
   int Children(const char *given, xarray<MockNode *> &out) const
   {
      out.truncate();
      xstring dir_text;
      Fold(given, dir_text);
      const char *dir = dir_text.get();
      for(int i = 1; i < nodes.count(); i++) {
         if(!strcmp(nodes[i]->dir.get(), dir))
            out.append(nodes[i].get_non_const());
      }
      if(loop_path.get() && !strcmp(loop_path.get(), dir))
         out.append(const_cast<MockNode *>(&loop_node));
      return out.count();
   }
   bool Remove(const char *path)
   {
      xstring p;
      for(int i = 1; i < nodes.count(); i++) {
         nodes[i]->Path(p);
         if(!strcmp(p.get(), path)) {
            nodes.remove(i);
            return true;
         }
      }
      return false;
   }
   // Moves one entry, a directory with what is below it.
   bool Rename(const char *from, const char *to)
   {
      MockNode *n = Find(from);
      if(!n || Find(to))
         return false;
      xstring dir, name;
      Split(to, dir, name);
      if(!IsDir(dir))
         return false;
      xstring old_path, new_dir;
      n->Path(old_path);
      n->dir.set(dir.get());
      n->name.set(name.get());
      // what was below a directory goes with it
      xstring new_path;
      n->Path(new_path);
      const size_t len = old_path.length();
      for(int i = 1; i < nodes.count(); i++) {
         const char *d = nodes[i]->dir.get();
         if(!strncmp(d, old_path, len) && (!d[len] || d[len] == '/')) {
            new_dir.setf("%s%s", new_path.get(), d + len);
            nodes[i]->dir.set(new_dir.get());
         }
      }
      return true;
   }
};

// "a/b/../c" relative to cwd: absolute, without "." and "..", never with a trailing slash.
inline void mock_resolve_path(const char *arg, const char *cwd, xstring &out)
{
   xstring joined;
   if(arg[0] == '/')
      joined.set(arg);
   else
      joined.setf("%s/%s", cwd, arg);
   out.set("");
   const char *p = joined.get();
   while(*p) {
      while(*p == '/')
         p++;
      if(!*p)
         break;
      const char *end = strchr(p, '/');
      size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
      if(len == 2 && p[0] == '.' && p[1] == '.') {
         const char *slash = strrchr(out.get() ? out.get() : "", '/');
         if(slash)
            out.truncate(static_cast<size_t>(slash - out.get()));
      } else if(!(len == 1 && p[0] == '.')) {
         out.append('/');
         out.append(p, len);
      }
      p += len;
   }
   if(out.length() == 0)
      out.set("/");
}

// A listening loopback socket on a free port; non-blocking.
inline int mock_listen_any(int *port)
{
   int fd = socket(AF_INET, SOCK_STREAM, 0);
   assert(fd >= 0);
   int one = 1;
   assert(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
   struct sockaddr_in sa;
   memset(&sa, 0, sizeof(sa));
   sa.sin_family = AF_INET;
   sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
   sa.sin_port = 0;
   assert(bind(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa)) == 0);
   assert(listen(fd, 8) == 0);
   assert(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
   socklen_t sl = sizeof(sa);
   assert(getsockname(fd, reinterpret_cast<struct sockaddr *>(&sa), &sl) == 0);
   *port = ntohs(sa.sin_port);
   return fd;
}

// The same, on a port that this process has not had before. lftp takes a server on the port
// of an earlier one for the same site, and remembers its home directory and listings.
// The ports are taken in turn from below the range that the system chooses from: left to
// itself it offers only a part of that range, which a long test uses up.
inline int mock_listen(int *port)
{
   const int first = 10000, count = 22000;
   static int offset = -1;
   static int taken = 0;
   if(offset < 0)
      offset = static_cast<int>(getpid() % count * 7919L % count);   // tests run at the same time
   for(; taken < count; taken++) {
      int fd = socket(AF_INET, SOCK_STREAM, 0);
      assert(fd >= 0);
      int one = 1;
      assert(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
      struct sockaddr_in sa;
      memset(&sa, 0, sizeof(sa));
      sa.sin_family = AF_INET;
      sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      *port = first + (offset + taken) % count;
      sa.sin_port = htons(static_cast<uint16_t>(*port));
      if(bind(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa)) == 0 && listen(fd, 8) == 0) {
         assert(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
         taken++;
         return fd;
      }
      assert(errno == EADDRINUSE);
      close(fd);
   }
   assert(!"every port was used");
   return -1;
}

// Reads what is there into `in`. False when the peer is gone.
// With a limit no more than that is taken into `in`, however much there is.
inline bool mock_recv_all(int fd, xstring &in, size_t limit = static_cast<size_t>(-1))
{
   char buf[1024];
   while(in.length() < limit) {
      const size_t room = limit - in.length();
      ssize_t n = recv(fd, buf, room < sizeof(buf) ? room : sizeof(buf), 0);
      if(n > 0) {
         in.append(buf, static_cast<size_t>(n));
         continue;
      }
      if(n == 0)
         return false;
      if(errno == EAGAIN || errno == EWOULDBLOCK)
         return true;
      if(errno == EINTR)
         continue;
      return false;
   }
   return true;
}

// Sends as much of `out` as fits; what was sent is removed. False on a dead connection.
inline bool mock_send_some(int fd, xstring &out)
{
   while(out.length() > 0) {
      ssize_t n = send(fd, out.get(), out.length(), MSG_NOSIGNAL);
      if(n > 0) {
         out.set_substr(0, static_cast<size_t>(n), "");
         continue;
      }
      if(n < 0 && errno == EINTR)
         continue;
      if(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
         return true;
      return false;
   }
   return true;
}

// ---------------------------------------------------------------------------
// HTTP
// ---------------------------------------------------------------------------

struct MockHttpClient {
   int fd;
   int ordinal;
   xstring in;
   xstring out;
   bool closing;
   bool held;        // a held answer waits for Release()
   xstring held_answer;
   xstring late;     // sent ahead of the reply to the next request
   MockHttpClient() : fd(-1), ordinal(0), closing(false), held(false) {}
};

// HTTP/1.1 over a MockTree: GET (directories give an Apache style index page),
// HEAD (both with Range), DELETE, MKCOL and MOVE; PROPFIND is answered with 405 unless EnablePropfind(). Redirects, hidden
// files, Basic authentication and a held HEAD answer are switches.
class MockHttpServer {
   enum { MAX_CLIENTS = 8 };
   struct Redirect {
      xstring_c path;
      int code;
      xstring_c location;
      Redirect() : code(302) {}
   };
   struct Failure {
      xstring_c path;
      int code;
      bool get_only;
      bool bare_only;
      Failure() : code(500), get_only(false), bare_only(false) {}
   };

   int listen_fd;
   int port_number;
   int next_ordinal;
   MockHttpClient clients[MAX_CLIENTS];
   RefArray<Redirect> redirects;
   RefArray<Failure> failures;
   xstring_c auth_user, auth_pass;
   xstring_c hold_path;
   xstring_c drop_path;
   int lose_move;
   xstring_c hold_method;
   bool propfind_on;
   bool propfind_garbage;
   xstring propfind_reply;      // if set: the whole answer to a PROPFIND with Depth: 1
   bool propfind_reply_close;
   xstring propfind0_reply;     // the same for Depth: 0, of propfind0_path or of any path
   bool propfind0_close;
   xstring_c propfind0_path;
   xstring head_reply;          // if set: the whole answer to a HEAD of head_path
   bool head_close;
   xstring_c head_path;
   int lose_deletes;
   xstring_c delete_appears;    // a file that is there once a DELETE was not carried out
   xstring_c delete_user, delete_pass;
   xstring head_late;           // of head_reply: what follows with the next reply
   xstring delete_reply;        // if set: the whole answer to a DELETE, which is not carried out
   bool delete_reply_hides;
   xstring lose_done_reply;     // of lose_done_path: the answer, if the connection is not lost
   int lose_done_deletes;
   xstring_c lose_done_path;
   xstring_c head_user, head_pass, head_auth_path;
   xstring_c put_spoils;        // a file of the host, changed when a PUT has come
   bool put_spoils_gone;
   bool head_for_get;           // head_reply answers a GET of head_path too

   void Appear()
   {
      if(delete_appears.get() && !tree.Has(delete_appears.get()))
         tree.AddFile(delete_appears.get(), "new");
   }

   MockHttpServer(const MockHttpServer &);
   MockHttpServer &operator=(const MockHttpServer &);

   void Drop(MockHttpClient &c)
   {
      if(c.fd >= 0)
         close(c.fd);
      c.fd = -1;
      c.in.set("");
      c.out.set("");
      c.held = false;
      c.held_answer.set("");
      c.late.set("");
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
         MockHttpClient *slot = 0;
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
         slot->fd = fd;
         slot->ordinal = ++next_ordinal;
         slot->closing = false;
         slot->held = false;
         accepted++;
      }
   }
   static const char *Reason(int code)
   {
      switch(code) {
      case 200: return "OK";
      case 201: return "Created";
      case 204: return "No Content";
      case 206: return "Partial Content";
      case 207: return "Multi-Status";
      case 301: return "Moved Permanently";
      case 302: return "Found";
      case 401: return "Unauthorized";
      case 403: return "Forbidden";
      case 404: return "Not Found";
      case 405: return "Method Not Allowed";
      case 409: return "Conflict";
      case 412: return "Precondition Failed";
      case 416: return "Requested Range Not Satisfiable";
      case 500: return "Internal Server Error";
      default: return "Status";
      }
   }
   // The body may hold NUL bytes.
   void AnswerBytes(MockHttpClient &c, int code, const char *extra_headers, const char *type, const char *body,
                    size_t len, bool head_only)
   {
      xstring r;
      r.setf("HTTP/1.1 %d %s\r\nContent-Length: %d\r\nContent-Type: %s\r\n%s%s\r\n", code, Reason(code),
             static_cast<int>(len), type, extra_headers, close_each ? "Connection: close\r\n" : "");
      if(close_each)
         c.closing = true;
      if(!head_only)
         r.append(body, len);
      c.out.append(r);
   }
   void Answer(MockHttpClient &c, int code, const char *extra_headers, const char *type, const char *body,
               bool head_only)
   {
      AnswerBytes(c, code, extra_headers, type, body, strlen(body), head_only);
   }
   // PROPFIND (Depth 0 or 1) of an existing path as a multi-status reply.
   // slash: the path ended in "/": a file is not there then, as for GET.
   void Propfind(MockHttpClient &c, const char *raw, const char *plain, bool slash)
   {
      const MockNode *n = tree.Find(plain);
      if(!n || (slash && !n->IsDir())) {
         Answer(c, 404, "", "text/plain", "not found", false);
         return;
      }
      if(propfind_garbage) {
         c.out.append("HTTP/1.1 207 Multi-Status\r\nTransfer-Encoding: chunked\r\nContent-Type: text/xml\r\n\r\nzz\r\n");
         return;
      }
      xstring xml;
      xml.set("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<D:multistatus xmlns:D=\"DAV:\">\n");
      AppendProps(n, plain, xml);
      if(n->IsDir() && strstr(raw, "\r\nDepth: 1\r\n")) {
         xarray<MockNode *> kids;
         tree.Children(plain, kids);
         for(int i = 0; i < kids.count(); i++) {
            if(kids[i]->hidden)   // left out of listings; asking for it by name finds it
               continue;
            xstring kid;
            kids[i]->Path(kid);
            AppendProps(kids[i], kid, xml);
         }
      }
      xml.append("</D:multistatus>\n");
      AnswerBytes(c, 207, "", "text/xml; charset=\"utf-8\"", xml.get(), xml.length(), false);
   }
   static void AppendProps(const MockNode *n, const char *path, xstring &xml)
   {
      xstring esc, href;
      Escape(path, esc);
      href.set(esc.get());
      if(n->IsDir() && href.last_char() != '/')
         href.append('/');
      xml.appendf("<D:response><D:href>%s</D:href><D:propstat><D:prop>", href.get());
      if(!n->IsDir())
         xml.appendf("<D:getcontentlength>%d</D:getcontentlength>", static_cast<int>(n->content.length()));
      xml.append("<D:getlastmodified>Wed, 01 Jan 2020 00:00:00 GMT</D:getlastmodified>");
      xml.append(n->IsDir() ? "<D:resourcetype><D:collection/></D:resourcetype>" : "<D:resourcetype/>");
      xml.append("</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>\n");
   }
   static void Escape(const char *s, xstring &out)
   {
      out.set(url::encode(s, URL_PATH_UNSAFE).get());
   }
   void IndexPage(const MockNode *dir, const char *path, xstring &page)
   {
      xarray<MockNode *> kids;
      tree.Children(path, kids);
      page.setf("<html><head><title>Index of %s</title></head><body><h1>Index of %s</h1><pre>\n", path, path);
      page.append("<a href=\"../\">../</a>\n");
      for(int i = 0; i < kids.count(); i++) {
         const MockNode *k = kids[i];
         if(k->hidden || k->unindexed)
            continue;
         xstring esc;
         Escape(k->name.get(), esc);
         xstring line;
         if(k->kind == MockNode::LINK_NODE && k->no_target)
            line.setf("<a href=\"%s\">%s</a>  Wed Jan  1 00:00:00 2020\n", esc.get(), k->name.get());
         else if(k->kind == MockNode::LINK_NODE)    // as squid shows it for ftp://
            line.setf("<a href=\"%s\">%s</a> Jan  1  2020 -> <A HREF=\"%s\">%s</A>\n", esc.get(), k->name.get(),
                      k->content.get(), k->content.get());
         else if(k->IsDir() && !k->noslash)
            line.setf("<a href=\"%s/\">%s/</a>                 01-Jan-2020 00:00      -\n", esc.get(), k->name.get());
         else
            line.setf("<a href=\"%s\">%s</a>                 01-Jan-2020 00:00 %6d\n", esc.get(), k->name.get(),
                      static_cast<int>(k->content.length()));
         page.append(line);
      }
      page.append("</pre></body></html>\n");
      (void)dir;
   }
   bool Authorized(const xstring &headers) const
   {
      if(!auth_user.get())
         return true;
      xstring token;
      BasicToken(auth_user.get(), auth_pass.get(), token);
      xstring needle;
      needle.setf("\r\nAuthorization: Basic %s\r\n", token.get());
      return strstr(headers.get(), needle.get()) != 0;
   }
   const Failure *FindFailure(const char *path, bool head, bool slash) const
   {
      for(int i = 0; i < failures.count(); i++) {
         if(!strcmp(failures[i]->path.get(), path) && !(failures[i]->get_only && head)
            && !(failures[i]->bare_only && slash))
            return failures[i].get();
      }
      return 0;
   }
   const Redirect *FindRedirect(const char *path) const
   {
      for(int i = 0; i < redirects.count(); i++) {
         if(!strcmp(redirects[i]->path.get(), path))
            return redirects[i].get();
      }
      return 0;
   }
   void Request(MockHttpClient &c, const xstring &raw)
   {
      xstring entry;
      entry.setf("c%d %s\n", c.ordinal, raw.get());
      log.append(entry);
      if(c.late.length() > 0) {
         c.out.append(c.late);
         c.late.set("");
      }

      const char *line_end = strstr(raw.get(), "\r\n");
      xstring request_line;
      request_line.nset(raw.get(), static_cast<int>(line_end - raw.get()));
      xstring method, target;
      const char *sp1 = strchr(request_line.get(), ' ');
      if(!sp1) {
         Answer(c, 400, "", "text/plain", "bad request", false);
         c.closing = true;
         return;
      }
      method.nset(request_line.get(), static_cast<int>(sp1 - request_line.get()));
      const char *sp2 = strchr(sp1 + 1, ' ');
      target.nset(sp1 + 1, static_cast<int>((sp2 ? sp2 : request_line.get() + request_line.length()) - (sp1 + 1)));
      // Through a proxy the target is an absolute URL: only its path matters here.
      // "ftp://" is what hftp (FTP through an HTTP proxy) asks for.
      const int scheme_len = !strncmp(target.get(), "http://", 7) ? 7 : !strncmp(target.get(), "ftp://", 6) ? 6 : 0;
      if(scheme_len) {
         const char *slash = strchr(target.get() + scheme_len, '/');
         xstring cut;
         cut.set(slash ? slash : "/");
         target.set(cut.get());
      }
      // A literal "?" starts the query, which names no file (a "?" of a name comes as %3F).
      xstring named;
      named.set(target.get());
      named.truncate_at('?');
      xstring path;
      path.set(url::decode(named.get()).get());
      // hftp names the root of the FTP server "/%2F".
      if(scheme_len == 6 && !strncmp(path.get(), "//", 2)) {
         xstring from_root;
         from_root.set(path.get() + 1);
         path.set(from_root.get());
      }
      const bool head = !strcmp(method.get(), "HEAD");

      if(!Authorized(raw)) {
         Answer(c, 401, "WWW-Authenticate: Basic realm=\"mock\"\r\n", "text/plain", "auth required", head);
         return;
      }
      xstring plain;   // the path without a trailing slash
      plain.set(path.get());
      while(plain.length() > 1 && plain.last_char() == '/')
         plain.truncate(plain.length() - 1);
      if(head && head_user.get() && !strcmp(path.get(), head_auth_path.get())) {
         xstring token, needle;
         BasicToken(head_user.get(), head_pass.get(), token);
         needle.setf("\r\nAuthorization: Basic %s\r\n", token.get());
         if(!strstr(raw.get(), needle.get())) {
            Answer(c, 401, "WWW-Authenticate: Basic realm=\"mock\"\r\n", "text/plain", "auth required", true);
            return;
         }
      }
      if((head || (head_for_get && !strcmp(method.get(), "GET"))) && head_reply.length() > 0
         && !strcmp(path.get(), head_path.get())) {
         c.out.append(head_reply);
         c.late.set(head_late);
         if(head_close)
            c.closing = true;
         return;
      }
      if(!strcmp(method.get(), "PROPFIND")) {
         if(propfind0_reply.length() > 0 && strstr(raw.get(), "\r\nDepth: 0\r\n")
            && (!propfind0_path.get() || !strcmp(path.get(), propfind0_path.get()))) {
            c.out.append(propfind0_reply);
            if(propfind0_close)
               c.closing = true;
         } else if(propfind_reply.length() > 0 && strstr(raw.get(), "\r\nDepth: 1\r\n")) {
            c.out.append(propfind_reply);
            if(propfind_reply_close)
               c.closing = true;
         } else if(propfind_on)
            Propfind(c, raw.get(), plain.get(), path.last_char() == '/');
         else
            Answer(c, 405, "Allow: GET, HEAD, DELETE, MKCOL, MOVE\r\n", "text/plain", "no", false);
         return;
      }

      if(!strcmp(method.get(), "GET") || head) {
         if(drop_path.get() && !strcmp(plain.get(), drop_path.get())) {
            Drop(c);
            return;
         }
         const Failure *fail = FindFailure(plain.get(), head, path.last_char() == '/');
         if(fail) {
            Answer(c, fail->code, "", "text/plain", "refused", head);
            return;
         }
         const Redirect *rd = FindRedirect(path.get());
         if(!rd)
            rd = FindRedirect(plain.get());
         if(rd) {
            xstring hdr;
            hdr.setf("Location: %s\r\n", rd->location.get());
            Answer(c, rd->code, hdr, "text/plain", "", head);
            return;
         }
         const MockNode *n = tree.Find(plain);
         if(!n || (!n->IsDir() && path.last_char() == '/')) {   // "file/" is not there, as on Apache
            Answer(c, 404, "", "text/plain", "not found", head);
            return;
         }
         if(n->IsDir()) {
            if(path.last_char() != '/') {
               xstring hdr;
               hdr.setf("Location: %s/\r\n", target.get());
               Answer(c, 301, hdr, "text/plain", "", head);
               return;
            }
            xstring page;
            IndexPage(n, plain, page);
            Answer(c, 200, "", "text/html", page, head);
            return;
         }
         xstring hdr;
         time_t t = static_cast<time_t>(n->mtime);
         struct tm tmv;
         gmtime_r(&t, &tmv);
         char date[64];
         strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &tmv);
         hdr.setf("Last-Modified: %s\r\n", date);
         const size_t total = n->content.length();
         const char *range = strstr(raw.get(), "\r\nRange: bytes=");
         if(range && !head && !no_length) {
            const long long first = atoll(range + 15);
            if(first >= static_cast<long long>(total)) {
               hdr.appendf("Content-Range: bytes */%d\r\n", static_cast<int>(total));
               Answer(c, 416, hdr, "text/plain", "", false);
               return;
            }
            hdr.appendf("Content-Range: bytes %lld-%d/%d\r\n", first, static_cast<int>(total) - 1,
                        static_cast<int>(total));
            AnswerBytes(c, 206, hdr, "application/octet-stream", n->content.get() + first,
                        total - static_cast<size_t>(first), false);
            return;
         }
         if(no_length) {
            c.out.appendf("HTTP/1.1 200 OK\r\n%sContent-Type: application/octet-stream\r\n\r\n", hdr.get());
            if(!head)
               c.out.append(n->content.get(), total);
            c.closing = true;
            return;
         }
         AnswerBytes(c, 200, hdr, "application/octet-stream", n->content.get(), total, head);
         return;
      }
      if(!strcmp(method.get(), "DELETE")) {
         if(lose_deletes > 0) {
            lose_deletes--;
            Appear();
            Drop(c);
            return;
         }
         if(delete_user.get()) {
            xstring token, needle;
            BasicToken(delete_user.get(), delete_pass.get(), token);
            needle.setf("\r\nAuthorization: Basic %s\r\n", token.get());
            if(!strstr(raw.get(), needle.get())) {
               Appear();
               Answer(c, 401, "WWW-Authenticate: Basic realm=\"mock\"\r\n", "text/plain", "auth required", false);
               return;
            }
         }
         const MockNode *n = tree.Find(plain);
         if(!n) {
            Answer(c, 404, "", "text/plain", "", false);
            return;
         }
         if(delete_reply.length() > 0) {
            c.out.append(delete_reply);
            if(delete_reply_hides) {
               propfind0_reply.set("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
               propfind0_path.set(path.get());
            }
            return;
         }
         // like a WebDAV server: a directory goes with everything below it
         if(n->IsDir())
            RemoveTree(plain);
         else
            tree.Remove(plain);
         if(lose_done_deletes > 0 && !strcmp(plain.get(), lose_done_path.get())) {
            lose_done_deletes--;
            if(lose_done_reply.length() > 0)
               c.out.append(lose_done_reply);
            else
               Drop(c);
            return;
         }
         Answer(c, 204, "", "text/plain", "", false);
         return;
      }
      if(!strcmp(method.get(), "MKCOL")) {
         if(tree.Has(plain)) {
            Answer(c, 405, "", "text/plain", "", false);
            return;
         }
         tree.AddDir(plain);
         Answer(c, 201, "", "text/plain", "", false);
         return;
      }
      if(!strcmp(method.get(), "MOVE")) {
         const char *dst = strstr(raw.get(), "\r\nDestination: ");
         if(!dst) {
            Answer(c, 400, "", "text/plain", "", false);
            return;
         }
         dst += 15;
         xstring d;
         d.nset(dst, static_cast<int>(strcspn(dst, "\r")));
         const char *after = strstr(d.get(), "://");
         const char *slash = after ? strchr(after + 3, '/') : 0;
         xstring to;
         to.set(url::decode(slash ? slash : "/").get());
         // ("hftp://" there: lftp writes its own scheme into the header)
         if((!strncmp(d.get(), "ftp://", 6) || !strncmp(d.get(), "hftp://", 7)) && !strncmp(to.get(), "//", 2)) {
            xstring from_root;
            from_root.set(to.get() + 1);
            to.set(from_root.get());
         }
         while(to.length() > 1 && to.last_char() == '/')
            to.truncate(to.length() - 1);
         // WebDAV: without "Overwrite: F" an existing target is deleted first, a collection with all below it;
         // with it the request fails (RFC 4918).
         if((tree.Find(plain) || lose_move == 2) && tree.Find(to)) {
            if(strstr(raw.get(), "\r\nOverwrite: F\r\n")) {
               Answer(c, 412, "", "text/plain", "", false);
               return;
            }
            if(tree.IsDir(to))
               RemoveTree(to);
            else
               tree.Remove(to);
         }
         if(!tree.Rename(plain, to))
            Answer(c, 409, "", "text/plain", "", false);
         else if(lose_move == 1) {
            lose_move = 2;
            Drop(c);
         }
         else
            Answer(c, 201, "", "text/plain", "", false);
         return;
      }
      Answer(c, 405, "", "text/plain", "", false);
   }
   // PUT /path with Content-Length: the file is the body. Any Range header is
   // ignored, as servers do. False: the body is not all there yet.
   bool Put(MockHttpClient &c, const xstring &raw)
   {
      const char *length = strstr(raw.get(), "\r\nContent-Length: ");
      if(!length)
         length = strstr(raw.get(), "\r\nContent-length: ");
      const size_t want = length ? static_cast<size_t>(atoll(length + 18)) : 0;
      size_t have = c.in.length();
      const bool drop = drop_put_after >= 0 && static_cast<long long>(have) >= drop_put_after
                        && static_cast<size_t>(drop_put_after) < want;
      if(!drop && have < want)
         return false;
      xstring target;
      target.nset(raw.get() + 4, static_cast<int>(strcspn(raw.get() + 4, " ")));
      const char *scheme = strstr(target.get(), "://");   // hftp
      if(scheme) {
         const char *slash = strchr(scheme + 3, '/');
         xstring cut;
         cut.set(slash ? slash : "/");
         target.set(cut.get());
      }
      xstring path;
      path.set(url::decode(target.get()).get());
      MockNode *n = tree.Find(path);
      if(!n)
         n = tree.AddFile(path);
      n->content.nset(c.in.get(), static_cast<int>(drop ? static_cast<size_t>(drop_put_after) : want));
      if(drop) {
         if(!drop_every_put)
            drop_put_after = -1;
         Drop(c);
         return true;
      }
      c.in.set_substr(0, want, "");
      SpoilLocalFile();
      Answer(c, 201, "", "text/plain", "", false);
      return true;
   }
   // The file which was uploaded from here is gone, or a directory with
   // something in it has taken its place.
   void SpoilLocalFile()
   {
      if(!put_spoils.get())
         return;
      (void)unlink(put_spoils.get());
      if(put_spoils_gone || mkdir(put_spoils.get(), 0755) != 0)
         return;
      xstring inside;
      inside.setf("%s/kept", put_spoils.get());
      const int fd = open(inside.get(), O_WRONLY | O_CREAT, 0644);
      if(fd >= 0)
         close(fd);
   }
   void RemoveTree(const char *path)
   {
      xarray<MockNode *> kids;
      tree.Children(path, kids);
      RefArray<xstring> names;
      for(int i = 0; i < kids.count(); i++) {
         xstring *p = new xstring;
         kids[i]->Path(*p);
         names.append(p);
      }
      for(int i = 0; i < names.count(); i++) {
         if(tree.IsDir(names[i]->get()))
            RemoveTree(names[i]->get());
         else
            tree.Remove(names[i]->get());
      }
      tree.Remove(path);
   }
   void Serve(MockHttpClient &c)
   {
      if(!mock_recv_all(c.fd, c.in)) {
         Drop(c);
         return;
      }
      while(!c.held && c.fd >= 0) {
         const char *start = c.in.get();
         const char *end = start ? strstr(start, "\r\n\r\n") : 0;
         if(!end)
            break;
         size_t len = static_cast<size_t>(end - start) + 4;
         xstring raw;
         raw.nset(start, static_cast<int>(len));
         c.in.set_substr(0, len, "");
         if(allow_put && !strncmp(raw.get(), "PUT ", 4)) {
            if(!Put(c, raw)) {
               raw.append(c.in.get(), c.in.length());   // wait for the body
               c.in.nset(raw.get(), static_cast<int>(raw.length()));
               break;
            }
            xstring entry;
            entry.setf("c%d %s\n", c.ordinal, raw.get());
            log.append(entry);
            continue;
         }
         // A request that is a HEAD for the held path waits.
         if(hold_path.get() && !strncmp(raw.get(), "HEAD ", 5)) {
            xstring needle;
            needle.setf("HEAD %s ", hold_path.get());
            if(!strncmp(raw.get(), needle.get(), needle.length())) {
               xstring entry;
               entry.setf("c%d %s\n", c.ordinal, raw.get());
               log.append(entry);
               c.held = true;
               c.held_answer.set(raw.get());
               return;
            }
         }
         if(hold_method.get() && !strncmp(raw.get(), hold_method.get(), strlen(hold_method.get()))) {
            xstring entry;
            entry.setf("c%d %s\n", c.ordinal, raw.get());
            log.append(entry);
            c.held = true;
            c.held_answer.set(raw.get());
            return;
         }
         Request(c, raw);
      }
   }
   void Flush(MockHttpClient &c)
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
   bool allow_put = false;             // PUT is taken
   long long drop_put_after = -1;      // once: the connection closes after this many bytes of a body
   bool drop_every_put = false;        // drop_put_after is not used up
   bool no_length = false;             // a file is sent without its length, whatever Range asks for
   bool close_each = false;            // every answer closes its connection and says so

   // The base64 text after "Authorization: Basic " for user and password.
   static void BasicToken(const char *user, const char *pass, xstring &out)
   {
      static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
      xstring want;
      want.setf("%s:%s", user, pass);
      const unsigned char *p = reinterpret_cast<const unsigned char *>(want.get());
      size_t n = want.length();
      out.set("");
      for(size_t i = 0; i < n; i += 3) {
         unsigned v = static_cast<unsigned>(p[i]) << 16;
         if(i + 1 < n)
            v |= static_cast<unsigned>(p[i + 1]) << 8;
         if(i + 2 < n)
            v |= p[i + 2];
         out.append(tbl[(v >> 18) & 63]);
         out.append(tbl[(v >> 12) & 63]);
         out.append(i + 1 < n ? tbl[(v >> 6) & 63] : '=');
         out.append(i + 2 < n ? tbl[v & 63] : '=');
      }
   }

   MockHttpServer() : listen_fd(-1), port_number(0), next_ordinal(0), lose_move(0), propfind_on(false), propfind_garbage(false),
                      propfind_reply_close(false), propfind0_close(false), head_close(false), lose_deletes(0),
                      delete_reply_hides(false), lose_done_deletes(0), put_spoils_gone(false),
                      head_for_get(false), accepted(0)
   {
      log.set("");
      g_mock_log = &log;
      listen_fd = mock_listen(&port_number);
   }
   ~MockHttpServer()
   {
      g_mock_log = 0;
      for(int i = 0; i < MAX_CLIENTS; i++)
         Drop(clients[i]);
      if(listen_fd >= 0)
         close(listen_fd);
   }
   int Port() const { return port_number; }
   // PROPFIND is answered with a multi-status reply (the session needs http:use-propfind on to ask).
   // garbage: the reply is chunked and its first chunk size is not a number.
   void EnablePropfind(bool garbage = false)
   {
      propfind_on = true;
      propfind_garbage = garbage;
   }
   // A PROPFIND with Depth: 1 is answered with these bytes, then_close: and the
   // connection is closed.
   void SetPropfindReply(const xstring &reply, bool then_close = false)
   {
      propfind_reply.set(reply);
      propfind_reply_close = then_close;
   }
   // The same for Depth: 0; with `path` only for the request for that path.
   void SetPropfind0Reply(const xstring &reply, bool then_close = false, const char *path = 0)
   {
      propfind0_reply.set(reply);
      propfind0_close = then_close;
      propfind0_path.set(path);
   }
   // A HEAD of exactly `path` is answered with these bytes.
   void SetHeadReply(const char *path, const xstring &reply, bool then_close = false)
   {
      head_path.set(path);
      head_reply.set(reply);
      head_close = then_close;
   }
   // The head of a HEAD reply is followed by `body` only once the next request
   // has come on that connection.
   void SetLateHeadBody(const char *body) { head_late.set(body); }
   void AnswerGetAsHead() { head_for_get = true; }
   // A DELETE is answered with this and not carried out; then_hidden: from then on
   // the Depth 0 PROPFIND of the name says 404.
   void SetDeleteReply(const char *reply, bool then_hidden = false)
   {
      delete_reply.set(reply);
      delete_reply_hides = then_hidden;
   }
   // The DELETE of `path` is carried out, and the connection is lost instead of
   // the answer; with `reply` that is the answer, as of a gateway.
   void LoseDoneDeletes(int count, const char *path, const char *reply = 0)
   {
      lose_done_deletes = count;
      lose_done_path.set(path);
      lose_done_reply.set(reply);
   }
   void RequireAuthForHead(const char *path, const char *user, const char *pass)
   {
      head_auth_path.set(path);
      head_user.set(user);
      head_pass.set(pass);
   }
   // When a PUT has come: `local` is removed (gone), or a non-empty directory
   // takes its place.
   void SpoilOnPut(const char *local, bool gone)
   {
      put_spoils.set(local);
      put_spoils_gone = gone;
   }
   // The next `count` DELETE requests are not carried out, their connections
   // close. `appears`: a file another client has made meanwhile.
   void LoseDeletes(int count, const char *appears = 0)
   {
      lose_deletes = count;
      delete_appears.set(appears);
   }
   // A DELETE without this login is answered with 401, and `appears` is made.
   void RequireAuthForDelete(const char *user, const char *pass, const char *appears = 0)
   {
      delete_user.set(user);
      delete_pass.set(pass);
      delete_appears.set(appears);
   }
   // Index pages leave this entry out, PROPFIND shows it.
   void HideFromIndex(const char *path)
   {
      MockNode *n = tree.Find(path);
      assert(n != 0);
      n->unindexed = true;
   }
   // GET and HEAD of `path` answer with a redirect.
   void AddRedirect(const char *path, int code, const char *location)
   {
      Redirect *r = new Redirect;
      r->path.set(path);
      r->code = code;
      r->location.set(location);
      redirects.append(r);
   }
   // GET and HEAD (only GET with get_only) of `path`, with or without a trailing
   // slash, answer with this status and no listing.
   void Fail(const char *path, int code, bool get_only = false)
   {
      Failure *x = new Failure;
      x->path.set(path);
      x->code = code;
      x->get_only = get_only;
      failures.append(x);
   }
   // As Fail(), but only for the name without a trailing slash: "name/" is answered
   // as if there were no failure.
   void FailBare(const char *path, int code)
   {
      Fail(path, code);
      failures[failures.count() - 1]->bare_only = true;
   }
   // GET and HEAD of `path`, with or without a trailing slash, get no answer: the
   // server closes the connection instead.
   void LoseConnection(const char *path) { drop_path.set(path); }
   // The next MOVE is done but its answer is lost. From then on a MOVE looks at the target before
   // the source, as some servers do.
   void LoseNextMoveAnswer() { lose_move = 1; }
   // Index pages and PROPFIND listings leave this entry out; the entry itself still exists.
   void Hide(const char *path)
   {
      MockNode *n = tree.Find(path);
      assert(n != 0);
      n->hidden = true;
   }
   // The index pages list this directory as "name", as some servers do (it then answers
   // a request for "name" with a redirect to "name/").
   void ListWithoutSlash(const char *path)
   {
      MockNode *n = tree.Find(path);
      assert(n != 0 && n->IsDir());
      n->noslash = true;
   }
   void RequireAuth(const char *user, const char *pass)
   {
      auth_user.set(user);
      auth_pass.set(pass);
   }
   // A HEAD request for this exact path is read but not answered until Release().
   void HoldHead(const char *path) { hold_path.set(path); }
   // A request that starts like this is read but neither carried out nor answered
   // until Release().
   void HoldMethod(const char *start) { hold_method.set(start); }
   void Release()
   {
      hold_path.set(0);
      hold_method.set(0);
      for(int i = 0; i < MAX_CLIENTS; i++) {
         if(clients[i].fd >= 0 && clients[i].held) {
            xstring raw;
            raw.set(clients[i].held_answer.get());
            clients[i].held = false;
            // answered like any other request, but not logged twice
            xstring saved;
            saved.set(log.get());
            Request(clients[i], raw);
            log.set(saved.get());
         }
      }
   }
   void Step()
   {
      Accept();
      for(int i = 0; i < MAX_CLIENTS; i++) {
         if(clients[i].fd >= 0)
            Serve(clients[i]);
         if(clients[i].fd >= 0)
            Flush(clients[i]);
      }
   }
   // The server loses every connection.
   void DropAll()
   {
      for(int i = 0; i < MAX_CLIENTS; i++)
         Drop(clients[i]);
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

// ---------------------------------------------------------------------------
// SFTP (version 3) on stdin and stdout
// ---------------------------------------------------------------------------

namespace mock_sftp {

enum {
   FXP_INIT = 1, FXP_VERSION = 2, FXP_OPEN = 3, FXP_CLOSE = 4, FXP_READ = 5, FXP_WRITE = 6, FXP_LSTAT = 7,
   FXP_FSTAT = 8, FXP_SETSTAT = 9, FXP_FSETSTAT = 10, FXP_OPENDIR = 11, FXP_READDIR = 12, FXP_REMOVE = 13,
   FXP_MKDIR = 14, FXP_RMDIR = 15, FXP_REALPATH = 16, FXP_STAT = 17, FXP_RENAME = 18, FXP_READLINK = 19,
   FXP_SYMLINK = 20, FXP_STATUS = 101, FXP_HANDLE = 102, FXP_DATA = 103, FXP_NAME = 104, FXP_ATTRS = 105,
   FXP_EXTENDED = 200
};
enum { OK = 0, END_OF_FILE = 1, NO_SUCH_FILE = 2, PERMISSION_DENIED = 3, FAILURE = 4, BAD_MESSAGE = 5, OP_UNSUPPORTED = 8 };

struct Reader {
   const unsigned char *p;
   size_t left;
   bool bad;
   Reader(const unsigned char *data, size_t n) : p(data), left(n), bad(false) {}
   unsigned U8() { if(left < 1) { bad = true; return 0; } left--; return *p++; }
   unsigned U32()
   {
      if(left < 4) { bad = true; left = 0; return 0; }
      unsigned v = (static_cast<unsigned>(p[0]) << 24) | (static_cast<unsigned>(p[1]) << 16)
                 | (static_cast<unsigned>(p[2]) << 8) | p[3];
      p += 4;
      left -= 4;
      return v;
   }
   unsigned long long U64()
   {
      unsigned long long hi = U32();
      return (hi << 32) | U32();
   }
   void String(xstring &s)
   {
      unsigned n = U32();
      if(bad || n > left) { bad = true; s.set(""); return; }
      s.nset(reinterpret_cast<const char *>(p), static_cast<int>(n));
      p += n;
      left -= n;
   }
};

struct Writer {
   xstring buf;
   void U8(unsigned v) { buf.append(static_cast<char>(v)); }
   void U32(unsigned v)
   {
      char b[4] = { static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8), static_cast<char>(v) };
      buf.append(b, 4);
   }
   void U64(unsigned long long v) { U32(static_cast<unsigned>(v >> 32)); U32(static_cast<unsigned>(v)); }
   void String(const char *s, size_t n)
   {
      if(!s)
         n = 0;
      U32(static_cast<unsigned>(n));
      if(n > 0)
         buf.append(s, n);
   }
   void String(const char *s) { String(s, s ? strlen(s) : 0); }
};

inline bool read_exact(int fd, void *dst, size_t n)
{
   char *p = static_cast<char *>(dst);
   while(n > 0) {
      ssize_t r = read(fd, p, n);
      if(r > 0) {
         p += r;
         n -= static_cast<size_t>(r);
         continue;
      }
      if(r < 0 && errno == EINTR)
         continue;
      return false;
   }
   return true;
}

inline bool write_exact(int fd, const char *src, size_t n)
{
   while(n > 0) {
      ssize_t r = write(fd, src, n);
      if(r > 0) {
         src += r;
         n -= static_cast<size_t>(r);
         continue;
      }
      if(r < 0 && errno == EINTR)
         continue;
      return false;
   }
   return true;
}

inline void put_attrs(Writer &w, const MockNode *n)
{
   unsigned type_bits = n->kind == MockNode::DIR_NODE ? 0040000u : n->kind == MockNode::LINK_NODE ? 0120000u : 0100000u;
   if(n->kind == MockNode::SPECIAL_NODE)
      type_bits = n->special == 'p' ? 0010000u : n->special == 's' ? 0140000u : n->special == 'c' ? 0020000u : 0060000u;
   w.U32(1 | 2 | 4 | 8);   // size, uid/gid, permissions, times
   w.U64(n->kind == MockNode::DIR_NODE ? 4096 : n->content.length());
   w.U32(1000);
   w.U32(1000);
   w.U32(type_bits | n->mode);
   w.U32(static_cast<unsigned>(n->mtime));
   w.U32(static_cast<unsigned>(n->mtime));
}

inline void long_name(const MockNode *n, const char *name, xstring &out)
{
   const char letter[2] = { n->special, 0 };
   const char *kind = n->kind == MockNode::DIR_NODE ? "d" : n->kind == MockNode::LINK_NODE ? "l"
                      : n->kind == MockNode::SPECIAL_NODE ? letter : "-";
   out.setf("%srw-r--r--    1 test     test     %8d Jan  1  2020 %s", kind,
            static_cast<int>(n->content.length()), name);
}

struct Handle {
   xstring_c id;
   xstring_c path;
   bool is_dir;
   bool listed;
   Handle() : is_dir(false), listed(false) {}
};

// One request per call. False when the client has gone.
class Server {
   MockTree tree;
   RefArray<Handle> handles;
   FILE *logf;
   int next_handle;
   xstring_c home;
   bool deny_locked;      // mode "denied": everything at or below /home/test/locked is PERMISSION_DENIED
   bool stall_opendir;    // mode "stall": OPENDIR is read and never answered
   bool stall_remove;     // mode "stallremove": REMOVE is read and never answered
   xstring release_path;  // mode "holdremove": REMOVE waits until this file exists

   void Log(const char *what, const char *arg)
   {
      if(!logf)
         return;
      xstring esc;
      for(const char *s = arg; *s; s++) {
         unsigned char ch = static_cast<unsigned char>(*s);
         if(ch < 32 || ch == '\\')
            esc.appendf("\\x%02x", ch);
         else
            esc.append(static_cast<char>(ch));
      }
      (void)fprintf(logf, "%s %s\n", what, esc.get() ? esc.get() : "");
      (void)fflush(logf);
   }
   void Send(const Writer &body)
   {
      char hdr[4];
      size_t n = body.buf.length();
      hdr[0] = static_cast<char>(n >> 24);
      hdr[1] = static_cast<char>(n >> 16);
      hdr[2] = static_cast<char>(n >> 8);
      hdr[3] = static_cast<char>(n);
      if(!write_exact(1, hdr, 4) || !write_exact(1, body.buf.get(), n))
         _exit(0);
   }
   void Status(unsigned id, unsigned code, const char *msg)
   {
      Writer w;
      w.U8(FXP_STATUS);
      w.U32(id);
      w.U32(code);
      w.String(msg);
      w.String("en");
      Send(w);
   }
   void Resolve(const char *arg, xstring &out) { mock_resolve_path(arg, home.get(), out); }
   Handle *FindHandle(const xstring &id)
   {
      for(int i = 0; i < handles.count(); i++) {
         if(!strcmp(handles[i]->id.get(), id.get()))
            return handles[i].get_non_const();
      }
      return 0;
   }
   void NewHandle(unsigned id, const char *path, bool is_dir)
   {
      Handle *h = new Handle;
      xstring hid;
      hid.setf("h%d", ++next_handle);
      h->id.set(hid.get());
      h->path.set(path);
      h->is_dir = is_dir;
      handles.append(h);
      Writer w;
      w.U8(FXP_HANDLE);
      w.U32(id);
      w.String(hid.get());
      Send(w);
   }
   void Names(unsigned id, const char *path, const MockNode *n, const char *name_override)
   {
      Writer w;
      w.U8(FXP_NAME);
      w.U32(id);
      w.U32(1);
      const char *name = name_override ? name_override : path;
      w.String(name);
      xstring ln;
      long_name(n, name, ln);
      w.String(ln.get());
      put_attrs(w, n);
      Send(w);
   }
   void RealPath(unsigned id, const char *path)
   {
      xstring r;
      Resolve(path, r);
      Writer w;
      w.U8(FXP_NAME);
      w.U32(id);
      w.U32(1);
      w.String(r.get());
      w.String(r.get());
      w.U32(0);   // no attributes
      Send(w);
   }
   bool IsLocked(const char *resolved) const
   {
      static const char locked[] = "/home/test/locked";
      return deny_locked && !strncmp(resolved, locked, sizeof(locked) - 1)
          && (resolved[sizeof(locked) - 1] == 0 || resolved[sizeof(locked) - 1] == '/');
   }
   void Stat(unsigned id, const char *path, bool follow)
   {
      xstring r;
      Resolve(path, r);
      if(IsLocked(r.get())) {
         Status(id, PERMISSION_DENIED, "Permission denied");
         return;
      }
      MockNode *n = tree.Find(r.get());
      for(int hops = 0; follow && n && n->kind == MockNode::LINK_NODE && hops < 8; hops++) {
         xstring t;
         xstring dir;
         const char *slash = strrchr(r.get(), '/');
         dir.nset(r.get(), static_cast<int>(slash == r.get() ? 1 : slash - r.get()));
         mock_resolve_path(n->content.get(), dir.get(), t);
         r.set(t.get());
         n = tree.Find(r.get());
      }
      if(!n) {
         Status(id, NO_SUCH_FILE, "No such file");
         return;
      }
      Writer w;
      w.U8(FXP_ATTRS);
      w.U32(id);
      put_attrs(w, n);
      Send(w);
   }
   void ReadDir(unsigned id, Handle *h)
   {
      if(h->listed) {
         Status(id, END_OF_FILE, "EOF");
         return;
      }
      h->listed = true;
      xarray<MockNode *> kids;
      tree.Children(h->path.get(), kids);
      for(int i = kids.count() - 1; i >= 0; i--) {
         if(kids[i]->hidden)
            kids.remove(i);   // exists, and STAT finds it, but the listing does not show it
      }
      Writer w;
      w.U8(FXP_NAME);
      w.U32(id);
      w.U32(static_cast<unsigned>(kids.count()));
      for(int i = 0; i < kids.count(); i++) {
         w.String(kids[i]->name.get(), strlen(kids[i]->name.get()));
         xstring ln;
         long_name(kids[i], kids[i]->name.get(), ln);
         w.String(ln.get(), ln.length());
         put_attrs(w, kids[i]);
      }
      Send(w);
   }
   void BuildTree(const char *mode)
   {
      tree.AddDir("/home/test");
      tree.AddFile("/home/test/a.txt", "hello");
      tree.AddDir("/home/test/sub");
      tree.AddFile("/home/test/sub/inner.txt", "xy");
      tree.AddLink("/home/test/link", "a.txt");
      if(!strcmp(mode, "hostile")) {
         tree.AddRaw("/home/test", "a\nDELE x");
         tree.AddRaw("/home/test", "~root");
         tree.AddRaw("/home/test", "../evil");
         tree.AddRaw("/home/test", "bad/name");
         // names that are URLs when typed bare
         tree.AddFile("/home/test/bm:x", "bm");
         tree.AddFile("/home/test/slot:y", "slot");
         tree.AddFile("/home/test/file:z", "file");
         // a directory whose name survives the parser and is no operand, with children
         MockNode *bad = tree.AddRaw("/home/test", "x\nDELE y");
         bad->kind = MockNode::DIR_NODE;
         bad->mode = 0755;
         tree.AddFile("/home/test/x\nDELE y/inside", "z");
      }
      if(!strcmp(mode, "tilde")) {
         // directories whose names a client might take for a home directory
         tree.AddFile("/home/test/x1", "home");
         tree.AddFile("/home/test/~/x1", "literal");
         tree.AddFile("/home/test/tree/~/x1", "literal");
         tree.AddFile("/home/test/tree/~bob/x1", "literal");
      }
      if(!strcmp(mode, "denied")) {
         tree.AddDir("/home/test/locked");
         tree.AddFile("/home/test/locked/secret.txt", "s");
         deny_locked = true;
      }
      if(!strcmp(mode, "special")) {
         // FIFOs, sockets and devices beside files, also below a directory
         tree.AddSpecial("/home/test/pipe", 'p');
         tree.AddSpecial("/home/test/s.sock", 's');
         tree.AddSpecial("/home/test/tty", 'c');
         tree.AddSpecial("/home/test/disk", 'b');
         tree.AddSpecial("/home/test/dest/a.txt", 'p');
         tree.AddFile("/home/test/tree/f", "1");
         tree.AddSpecial("/home/test/tree/p", 'p');
         tree.AddSpecial("/home/test/tree/q.sock", 's');
      }
      if(!strcmp(mode, "hidden")) {
         // a link that READDIR does not show, whose STAT follows it to a file
         tree.AddLink("/home/test/hl", "a.txt");
         tree.Find("/home/test/hl")->hidden = true;
      }
      if(!strcmp(mode, "stall"))
         stall_opendir = true;
      if(!strcmp(mode, "stallremove"))
         stall_remove = true;
      if(!strcmp(mode, "tree") || !strcmp(mode, "stallremove") || !strcmp(mode, "holdremove")) {
         // trees to change: links to directories, a name that cannot be sent, a move
         tree.AddFile("/home/test/tree/f1", "1");
         tree.AddFile("/home/test/tree/.hid", "h");
         tree.AddFile("/home/test/tree/sub/f2", "2");
         tree.AddLink("/home/test/tree/dl", "../keep");
         tree.AddRaw("/home/test/tree", "a\nb");
         tree.AddFile("/home/test/keep/precious", "p");
         tree.AddLink("/home/test/dlink", "keep");
         tree.AddFile("/home/test/clean/c1", "1");
         tree.AddFile("/home/test/clean/sub/c2", "2");
         tree.AddFile("/home/test/mv/m1", "1");
         tree.AddFile("/home/test/mv/m2", "new");
         tree.AddFile("/home/test/dest/m2", "old");
      }
      if(!strcmp(mode, "links")) {
         // a link to a file below the top directory of a tree
         tree.AddFile("/home/test/tree/stale", "s");
         tree.AddLink("/home/test/tree/sub/l", "../../keep/precious");
         tree.AddFile("/home/test/keep/precious", "p");
      }
      if(!strcmp(mode, "data")) {
         // files to read: bytes with NUL and CRLF, one that takes several READs, a "~" name
         xstring bytes;
         mock_pattern(bytes, 1000);
         tree.AddFile("/home/test/bin.dat")->content.set(bytes);
         mock_pattern(bytes, 100000);
         tree.AddFile("/home/test/big.dat")->content.set(bytes);
         tree.AddFile("/home/test/sub/~tilde", "tilde file");
         tree.AddFile("/home/test/empty.dat");
      }
   }

public:
   Server(const char *mode, const char *log_path)
      : logf(0), next_handle(0), deny_locked(false), stall_opendir(false), stall_remove(false)
   {
      home.set("/home/test");
      BuildTree(mode);
      if(log_path && *log_path) {
         logf = fopen(log_path, "a");
         if(!strcmp(mode, "holdremove"))
            release_path.setf("%s.release", log_path);
      }
   }
   ~Server()
   {
      if(logf)
         fclose(logf);
   }
   bool Handle1()
   {
      unsigned char lenb[4];
      if(!read_exact(0, lenb, 4))
         return false;
      size_t len = (static_cast<size_t>(lenb[0]) << 24) | (static_cast<size_t>(lenb[1]) << 16)
                 | (static_cast<size_t>(lenb[2]) << 8) | lenb[3];
      if(len == 0 || len > (1u << 20))
         return false;
      xstring body;
      body.get_space(len);
      if(!body.get() || !read_exact(0, body.get_non_const(), len))
         return false;
      body.set_length(len);
      Reader r(reinterpret_cast<const unsigned char *>(body.get()), len);
      unsigned type = r.U8();
      if(type == FXP_INIT) {
         Log("INIT", "");
         Writer w;
         w.U8(FXP_VERSION);
         w.U32(3);
         Send(w);
         return true;
      }
      unsigned id = r.U32();
      xstring a, b;
      switch(type) {
      case FXP_REALPATH:
         r.String(a);
         Log("REALPATH", a.get());
         RealPath(id, a.get());
         break;
      case FXP_STAT:
      case FXP_LSTAT:
         r.String(a);
         Log(type == FXP_STAT ? "STAT" : "LSTAT", a.get());
         Stat(id, a.get(), type == FXP_STAT);
         break;
      case FXP_OPENDIR: {
         r.String(a);
         Log("OPENDIR", a.get());
         xstring p;
         Resolve(a.get(), p);
         tree.Follow(p, p);
         if(stall_opendir)
            break;                  // no answer, ever: the client has to give up
         if(IsLocked(p.get()))
            Status(id, PERMISSION_DENIED, "Permission denied");
         else if(!tree.IsDir(p))
            Status(id, NO_SUCH_FILE, "No such directory");
         else
            NewHandle(id, p, true);
         break;
      }
      case FXP_READDIR: {
         r.String(a);
         Log("READDIR", "");
         Handle *h = FindHandle(a);
         if(!h || !h->is_dir)
            Status(id, FAILURE, "bad handle");
         else
            ReadDir(id, h);
         break;
      }
      case FXP_CLOSE:
         r.String(a);
         Log("CLOSE", "");
         for(int i = 0; i < handles.count(); i++) {
            if(!strcmp(handles[i]->id.get(), a.get())) {
               handles.remove(i);
               break;
            }
         }
         Status(id, OK, "OK");
         break;
      case FXP_READLINK: {
         r.String(a);
         Log("READLINK", a.get());
         xstring p;
         Resolve(a.get(), p);
         MockNode *n = tree.Find(p);
         if(!n || n->kind != MockNode::LINK_NODE)
            Status(id, NO_SUCH_FILE, "not a link");
         else
            Names(id, n->content.get(), n, n->content.get());
         break;
      }
      case FXP_OPEN: {
         r.String(a);
         Log("OPEN", a.get());
         xstring p;
         Resolve(a.get(), p);
         MockNode *n = tree.Find(p);
         if(!n || n->IsDir())
            Status(id, NO_SUCH_FILE, "No such file");
         else
            NewHandle(id, p, false);
         break;
      }
      case FXP_READ: {
         r.String(a);
         unsigned long long off = r.U64();
         unsigned want = r.U32();
         Log("READ", "");
         Handle *h = FindHandle(a);
         MockNode *n = h ? tree.Find(h->path.get()) : 0;
         if(!n || off >= n->content.length()) {
            Status(id, END_OF_FILE, "EOF");
            break;
         }
         size_t avail = n->content.length() - static_cast<size_t>(off);
         if(avail > want)
            avail = want;
         Writer w;
         w.U8(FXP_DATA);
         w.U32(id);
         w.String(n->content.get() + off, avail);
         Send(w);
         break;
      }
      case FXP_REMOVE:
      case FXP_RMDIR:
      case FXP_MKDIR: {
         r.String(a);
         Log(type == FXP_REMOVE ? "REMOVE" : type == FXP_RMDIR ? "RMDIR" : "MKDIR", a.get());
         xstring p;
         Resolve(a.get(), p);
         tree.FollowParent(p, p);
         if(type == FXP_MKDIR) {
            if(tree.Has(p))
               Status(id, FAILURE, "exists");
            else {
               tree.AddDir(p);
               Status(id, OK, "OK");
            }
            break;
         }
         xarray<MockNode *> kids;
         MockNode *n = tree.Find(p);
         if(type == FXP_REMOVE && stall_remove)
            break;                  // the change is never confirmed
         // this process serves nothing else meanwhile; bounded so that it cannot outlive a failed test
         for(int i = 0; type == FXP_REMOVE && release_path.length() > 0 && i < 30000
             && access(release_path, F_OK) != 0; i++)
            usleep(1000);
         if(!n || (type == FXP_REMOVE) == n->IsDir())
            Status(id, NO_SUCH_FILE, "No such file");
         else if(n->IsDir() && tree.Children(p, kids) > 0)
            Status(id, FAILURE, "Directory not empty");
         else {
            tree.Remove(p);
            Status(id, OK, "OK");
         }
         break;
      }
      case FXP_RENAME: {
         r.String(a);
         r.String(b);
         Log("RENAME", a.get());
         xstring p, q;
         Resolve(a.get(), p);
         Resolve(b.get(), q);
         tree.FollowParent(p, p);
         tree.FollowParent(q, q);
         Status(id, tree.Rename(p, q) ? OK : FAILURE, "rename");
         break;
      }
      case FXP_SYMLINK: {
         // old path (the text of the link), then the new path (the link)
         r.String(a);
         r.String(b);
         xstring both;
         both.setf("%s -> %s", b.get(), a.get());
         Log("SYMLINK", both.get());
         xstring q;
         Resolve(b.get(), q);
         if(tree.Has(q)) {
            Status(id, FAILURE, "exists");
         } else {
            tree.AddLink(q, a);
            Status(id, OK, "OK");
         }
         break;
      }
      case FXP_SETSTAT: {
         r.String(a);
         unsigned flags = r.U32();
         Log("SETSTAT", a.get());
         xstring p;
         Resolve(a.get(), p);
         tree.FollowParent(p, p);
         MockNode *n = tree.Find(p);
         if(!n) {
            Status(id, NO_SUCH_FILE, "No such file");
            break;
         }
         if(flags & 1)
            (void)r.U64();
         if(flags & 2) {
            (void)r.U32();
            (void)r.U32();
         }
         if(flags & 4)
            n->mode = r.U32() & 07777;
         Status(id, OK, "OK");
         break;
      }
      default:
         Log("UNSUPPORTED", "");
         Status(id, OP_UNSUPPORTED, "Operation unsupported");
         break;
      }
      return true;
   }
};

} // namespace mock_sftp

// Runs an SFTP server (protocol version 3) on stdin and stdout until the client
// closes the connection. `mode` is "plain", "tilde" (directories named "~"), "hostile" (names that are data, among them
// a directory "x\nDELE y" that holds a file "inside"), "denied" (a directory
// `locked` that refuses everything), "tree" (trees to remove and move, links to directories),
// "stallremove" (the same, and REMOVE is never answered), "holdremove" (the same, and REMOVE waits until the file
// "<log file>.release" exists), "hidden" (the plain tree and a link `hl` to a.txt that
// a listing leaves out), "special" (the plain tree with FIFOs, sockets and devices), "stall" (OPENDIR is never answered) or "data" (the
// plain tree and files to read: bin.dat, big.dat, empty.dat and sub/~tilde),
// "links" (a tree with a link to a file in a sub-directory), optionally followed by
// ",<log file>": the requests are appended there, one per line, with control
// characters as \xNN.
inline int mock_sftp_main(const char *mode)
{
   xstring m;
   m.set(mode ? mode : "plain");
   const char *comma = strchr(m.get(), ',');
   xstring kind, log_path;
   if(comma) {
      kind.nset(m.get(), static_cast<int>(comma - m.get()));
      log_path.set(comma + 1);
   } else {
      kind.set(m.get());
   }
   mock_sftp::Server srv(kind.get(), log_path.get());
   while(srv.Handle1()) {
   }
   return 0;
}

#endif // API_MOCK_FS_H
