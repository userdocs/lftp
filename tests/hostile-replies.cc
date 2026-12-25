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

// Malformed server replies are refused, and unusual valid ones still work.
// The servers are this program itself: run as "ssh" through
// sftp:connect-program and fish:connect-program, or forked to listen on the
// loopback address (FTP, HTTP). Every case runs in a child
// process of its own, so that one crash does not hide the others.
// "hostile-replies <case>" runs one case.

#include <config.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <errno.h>
#include "ArgV.h"
#include "FileAccess.h"
#include "FileSet.h"
#include "Job.h"
#include "LsCache.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "buffer.h"
#include "buffer_std.h"
#include "log.h"
#include "misc.h"
#include "network.h"
#include "url.h"

// A count taken from a server must not become a huge allocation: the builder
// overcommits, so the memory a case may take is limited.
#if defined(__SANITIZE_ADDRESS__)
# define UNDER_ASAN 1
#elif defined(__has_feature)
# if __has_feature(address_sanitizer)
#  define UNDER_ASAN 1
# endif
#endif
#ifdef UNDER_ASAN
extern "C" const char *__asan_default_options() { return "max_allocation_size_mb=2048"; }
static void limit_memory() {}
#else
static void limit_memory()
{
   struct rlimit limit = { 1u << 30, 1u << 30 };
   setrlimit(RLIMIT_AS, &limit);
}
#endif

static int failures;
static const char *case_name = "";
static char self_path[4096];

#define CHECK(cond) \
   do { \
      if(!(cond)) { \
         fprintf(stderr, "FAIL: %s: line %d: %s\n", case_name, __LINE__, #cond); \
         failures++; \
      } \
   } while(0)

static const size_t NAME_LIMIT = 0x10000;   // the longest name a listing may give

// ---------------------------------------------------------------------------
// What the mock servers write and read
// ---------------------------------------------------------------------------

static bool write_all(int fd, const char *src, size_t n)
{
   while(n > 0) {
      const ssize_t r = write(fd, src, n);
      if(r > 0) {
         src += r;
         n -= static_cast<size_t>(r);
      } else if(!(r < 0 && errno == EINTR)) {
         return false;
      }
   }
   return true;
}

static void must_write(int fd, const char *src, size_t n)
{
   if(!write_all(fd, src, n))
      _exit(0);   // the client has gone
}

static void must_write(int fd, const char *s) { must_write(fd, s, strlen(s)); }

static void fill(xstring &out, char c, size_t n)
{
   out.set("");
   out.get_space(n);
   memset(out.get_non_const(), c, n);
   out.set_length(n);
}

static bool read_all(int fd, void *dst, size_t n)
{
   char *p = static_cast<char *>(dst);
   while(n > 0) {
      const ssize_t r = read(fd, p, n);
      if(r > 0) {
         p += r;
         n -= static_cast<size_t>(r);
      } else if(!(r < 0 && errno == EINTR)) {
         return false;
      }
   }
   return true;
}

struct Out {
   xstring b;
   Out() { b.set(""); }
   void u8(unsigned v) { b.append(static_cast<char>(v)); }
   void u32(unsigned v)
   {
      const char c[4] = { static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8),
                          static_cast<char>(v) };
      b.append(c, 4);
   }
   void u64(unsigned long long v) { u32(static_cast<unsigned>(v >> 32)); u32(static_cast<unsigned>(v)); }
   void str(const char *s, size_t n)
   {
      u32(static_cast<unsigned>(n));
      if(n > 0)
         b.append(s, n);
   }
   void str(const char *s) { str(s, strlen(s)); }
   void str(const xstring &s) { str(s.get(), s.length()); }
};

static void send_packet(const Out &o)
{
   Out head;
   head.u32(static_cast<unsigned>(o.b.length()));
   must_write(1, head.b.get(), head.b.length());
   must_write(1, o.b.get(), o.b.length());
}

// ---------------------------------------------------------------------------
// The SFTP server
// ---------------------------------------------------------------------------

enum {
   FXP_INIT = 1, FXP_VERSION = 2, FXP_OPEN = 3, FXP_CLOSE = 4, FXP_READ = 5, FXP_LSTAT = 7, FXP_FSTAT = 8,
   FXP_OPENDIR = 11, FXP_READDIR = 12, FXP_REMOVE = 13, FXP_REALPATH = 16, FXP_STAT = 17, FXP_READLINK = 19,
   FXP_STATUS = 101, FXP_HANDLE = 102, FXP_DATA = 103, FXP_NAME = 104, FXP_ATTRS = 105
};

static unsigned get32(const unsigned char *p)
{
   return (static_cast<unsigned>(p[0]) << 24) | (static_cast<unsigned>(p[1]) << 16)
          | (static_cast<unsigned>(p[2]) << 8) | p[3];
}

static char file_byte(unsigned long long off) { return static_cast<char>((off * 31 + off / 4099 + 7) & 0xFF); }

class SftpMock {
   const char *mode;
   int version;
   unsigned long long file_size;
   int listed;

   bool is(const char *m) const { return !strcmp(mode, m); }

   void attrs(Out &o, unsigned type_bits, unsigned long long size, int extended = 0, int aces = 0) const
   {
      unsigned flags = 1 | 4;   // size, permissions
      if(extended)
         flags |= 0x80000000u;
      if(aces)
         flags |= 0x40;
      o.u32(flags);
      if(version >= 4)
         o.u8(type_bits == 0040000u ? 2 : type_bits == 0120000u ? 3 : 1);
      o.u64(size);
      o.u32(type_bits | 0644);
      if(aces) {
         o.u32(static_cast<unsigned>(aces));
         for(int i = 0; i < aces; i++) {
            o.u32(0);
            o.u32(0);
            o.u32(1);
            o.str("");        // the smallest entry there is
         }
      }
      if(extended) {
         o.u32(static_cast<unsigned>(extended));
         for(int i = 0; i < extended; i++) {
            o.str("");
            o.str("");
         }
      }
   }
   void entry(Out &o, const xstring &name, const xstring &longname, unsigned type_bits, unsigned long long size = 5,
              int extended = 0, int aces = 0) const
   {
      o.str(name);
      if(version <= 3)
         o.str(longname);
      attrs(o, type_bits, size, extended, aces);
   }
   void plain_entry(Out &o, const char *name, unsigned type_bits = 0100000u, unsigned long long size = 5,
                    int extended = 0, int aces = 0) const
   {
      xstring n, l;
      n.set(name);
      l.setf("%crw-r--r--    1 test     test            5 Jan  1  2020 %s",
             type_bits == 0040000u ? 'd' : type_bits == 0120000u ? 'l' : '-', name);
      entry(o, n, l, type_bits, size, extended, aces);
   }
   void status(unsigned id, unsigned code) const
   {
      Out o;
      o.u8(FXP_STATUS);
      o.u32(id);
      o.u32(code);
      o.str("");
      o.str("");
      send_packet(o);
   }
   // nothing after the code: no message and no language
   void bare_status(unsigned id, unsigned code) const
   {
      Out o;
      o.u8(FXP_STATUS);
      o.u32(id);
      o.u32(code);
      send_packet(o);
   }
   void name_header(Out &o, unsigned id, unsigned count) const
   {
      o.u8(FXP_NAME);
      o.u32(id);
      o.u32(count);
   }

   void list(unsigned id)
   {
      if(listed++) {
         status(id, 1);
         return;
      }
      Out o;
      if(is("string-length")) {
         name_header(o, id, 1);
         o.u32(0xFFFFFFFFu);
         o.u32(0);
         o.u32(0);
         o.u32(0);
      } else if(is("data-for-readdir")) {
         o.u8(FXP_DATA);
         o.u32(id);
         o.str("abcdefgh");
      } else if(is("longname-stack")) {
         name_header(o, id, 1);
         xstring n, l, pad;
         n.set("f");
         fill(pad, 'x', 12 << 20);
         l.vset("-rw-r--r-- 1 u g 5 Jan  1  2020 ", pad.get(), (const char *)0);
         entry(o, n, l, 0100000u);
      } else if(is("name-too-long") || is("name-at-limit")) {
         name_header(o, id, 3);
         plain_entry(o, "a");
         xstring n;
         fill(n, 'n', is("name-at-limit") ? NAME_LIMIT : NAME_LIMIT + 1);
         plain_entry(o, n);
         plain_entry(o, "b");
      } else if(is("symlink-too-long")) {
         name_header(o, id, 1);
         plain_entry(o, "l", 0120000u);
      } else if(is("negative-size")) {
         name_header(o, id, 1);
         plain_entry(o, "f", 0100000u, 0xFFFFFFFFFFFFFFFEull);
      } else if(is("many-names")) {
         name_header(o, id, 5000);
         xstring pad;
         fill(pad, 'p', 200);
         for(int i = 0; i < 5000; i++) {
            xstring n;
            n.setf("file-%05d-%s", i, pad.get());
            plain_entry(o, n);
         }
      } else if(is("attributes-v3")) {
         name_header(o, id, 2);
         plain_entry(o, "a", 0100000u, 5, 3);
         plain_entry(o, "b", 0100000u, 5, 1);
      } else if(is("attributes-v4")) {
         name_header(o, id, 2);
         plain_entry(o, "a", 0100000u, 5, 3, 4);
         plain_entry(o, "b", 0100000u, 5, 0, 1);
      } else {
         name_header(o, id, 1);
         plain_entry(o, "a");
      }
      send_packet(o);
   }

   void read_reply(unsigned id, unsigned long long off, unsigned want)
   {
      if(is("length-overflow")) {
         // the length of the packet and of its string are both false
         Out o;
         o.u32(0x7FFFFFFFu);
         o.u8(FXP_DATA);
         o.u32(id);
         o.u32(30000);
         o.b.append("SSSSSSSSSS");
         must_write(1, o.b.get(), o.b.length());
         return;
      }
      if(is("length-huge") || is("length-negative")) {
         Out o;
         o.u32(is("length-huge") ? 0x10000000u : 0xFFFFFFF0u);
         o.u8(FXP_DATA);
         o.u32(id);
         must_write(1, o.b.get(), o.b.length());
         return;
      }
      if(is("name-for-read")) {
         Out o;
         name_header(o, id, 0);
         o.u8(1);
         send_packet(o);
         return;
      }
      if(off >= file_size) {
         status(id, 1);
         return;
      }
      unsigned long long n = file_size - off;
      if(n > want)
         n = want;
      if(is("data-too-long"))
         n = want + 1000ull;
      Out o;
      o.u8(FXP_DATA);
      o.u32(id);
      o.u32(static_cast<unsigned>(n));
      xstring data;
      fill(data, 0, n);
      for(unsigned long long i = 0; i < n; i++)
         data.get_non_const()[i] = file_byte(off + i);
      o.b.append(data.get(), data.length());
      send_packet(o);
   }

   void handle_reply(unsigned id) const
   {
      Out o;
      if(is("handle-length")) {
         o.u8(FXP_HANDLE);
         o.u32(id);
         o.u32(0x80000000u);
         o.u32(0);
      } else if(is("attrs-for-open")) {
         o.u8(FXP_ATTRS);
         o.u32(id);
         attrs(o, 0100000u, 5);
      } else {
         o.u8(FXP_HANDLE);
         o.u32(id);
         o.str("h");
      }
      send_packet(o);
   }

public:
   explicit SftpMock(const char *m) : mode(m), version(3), file_size(1000), listed(0)
   {
      if(is("ace-count") || is("attributes-v4"))
         version = 4;
      if(is("data-1m"))
         file_size = (3u << 20) + 5;
      if(is("data-17m"))
         file_size = (17u << 20) + 100;
      if(is("data-too-long"))
         file_size = 100000;
   }

   bool step()
   {
      unsigned char head[4];
      if(!read_all(0, head, 4))
         return false;
      const unsigned len = get32(head);
      if(len < 1 || len > (1u << 20))
         return false;
      xstring body;
      fill(body, 0, len);
      if(!read_all(0, body.get_non_const(), len))
         return false;
      const unsigned char *p = reinterpret_cast<const unsigned char *>(body.get());
      const unsigned type = p[0];
      if(type == FXP_INIT) {
         if(is("greeting-pty-line")) {
            xstring line;
            fill(line, 'x', 100000);
            must_write(2, line.get(), line.length());
            return true;
         }
         if(is("long-lines-legit")) {
            xstring line;
            fill(line, 'x', 60000);
            line.append('\n');
            must_write(2, line.get(), line.length());
         }
         Out o;
         o.u8(FXP_VERSION);
         if(!is("version-short"))
            o.u32(static_cast<unsigned>(version));
         send_packet(o);
         return true;
      }
      if(len < 5)
         return false;
      const unsigned id = get32(p + 1);
      xstring arg;
      if(len >= 9) {
         const unsigned n = get32(p + 5);
         if(n <= len - 9)
            arg.nset(body.get() + 9, static_cast<int>(n));
      }
      Out o;
      switch(type) {
      case FXP_REALPATH: {
         xstring home;
         if(is("home-too-long")) {
            fill(home, 'h', NAME_LIMIT + 1);
            home.get_non_const()[0] = '/';
         } else {
            home.set("/home/test");
         }
         name_header(o, id, 1);
         o.str(home);
         if(version <= 3)
            o.str(home);
         o.u32(0);
         if(version >= 4)
            o.u8(2);
         send_packet(o);
         break;
      }
      case FXP_STAT:
      case FXP_LSTAT:
      case FXP_FSTAT:
         o.u8(FXP_ATTRS);
         o.u32(id);
         if(is("ace-count")) {
            o.u32(0x40);
            o.u8(2);
            o.u32(0xFFFFFFF0u);
         } else if(is("extended-count")) {
            o.u32(0x80000000u);
            o.u32(0xFFFFFFF0u);
         } else if(type == FXP_FSTAT) {
            attrs(o, 0100000u, file_size);
         } else {
            attrs(o, 0040000u, 4096, is("attributes-v3") ? 2 : 0, is("attributes-v4") ? 2 : 0);
         }
         send_packet(o);
         break;
      case FXP_OPENDIR:
         listed = 0;
         if(is("pty-line-stack") || is("pty-line-endless")) {
            xstring line;
            if(is("pty-line-stack")) {
               fill(line, 'x', 12 << 20);
               line.append('\n');
            } else {
               fill(line, 'x', 100000);
            }
            must_write(2, line.get(), line.length());
            break;            // and no answer
         }
         if(is("long-lines-legit")) {
            xstring line;
            fill(line, 'y', 60000);
            line.append('\n');
            must_write(2, line.get(), line.length());
         }
         handle_reply(id);
         break;
      case FXP_OPEN:
         handle_reply(id);
         break;
      case FXP_READDIR:
         list(id);
         break;
      case FXP_READ: {
         const unsigned n = get32(p + 5);
         const unsigned char *q = p + 9 + n;
         const unsigned long long off = (static_cast<unsigned long long>(get32(q)) << 32) | get32(q + 4);
         read_reply(id, off, get32(q + 8));
         break;
      }
      case FXP_READLINK: {
         xstring target;
         fill(target, 't', NAME_LIMIT + 1);
         name_header(o, id, 1);
         plain_entry(o, target, 0120000u);
         send_packet(o);
         break;
      }
      case FXP_REMOVE:
         bare_status(id, arg.ends_with("gone") ? 2 : 0);
         break;
      default:
         status(id, 0);
         break;
      }
      return true;
   }
};

// ---------------------------------------------------------------------------
// The FISH server: it answers the commands and runs none of them
// ---------------------------------------------------------------------------

static bool read_line(xstring &line)
{
   line.set("");
   char c;
   while(read_all(0, &c, 1)) {
      if(c == '\n')
         return true;
      line.append(c);
   }
   return false;
}

static int mock_fish(const char *mode)
{
   xstring big;
   if(!strcmp(mode, "greeting-line")) {
      fill(big, 'x', 100000);
      must_write(1, big.get(), big.length());
   } else {
      if(!strcmp(mode, "long-lines-legit")) {
         fill(big, 'x', 60000);
         big.append('\n');
         must_write(1, big.get(), big.length());
         must_write(2, big.get(), big.length());
      }
      must_write(1, "FISH:\n");
   }
   xstring line, command;
   command.set("");
   while(read_line(line)) {
      if(line.length() > 0 && line[0] == '#') {
         command.set(line);
         continue;
      }
      if(command.begins_with("#FISH")) {
         must_write(1, "\n### 200\n");
      } else if(command.begins_with("#VER")) {
         must_write(1, "### 000\n");
      } else if(command.begins_with("#PWD")) {
         if(!strcmp(mode, "home-long")) {
            fill(big, 'x', 99);
            big.append('\n');
            must_write(1, "/");
            for(int i = 0; i < 2000; i++)
               must_write(1, big.get(), big.length());
            must_write(1, "### 200\n");
         } else if(!strcmp(mode, "reply-endless") || !strcmp(mode, "reply-line")) {
            fill(big, 'x', 100000);
            must_write(1, big.get(), big.length());
            if(!strcmp(mode, "reply-line"))
               must_write(1, "\n### 200\n");
         } else {
            must_write(1, "/home/test\n### 200\n");
         }
      } else if(command.begins_with("#CWD") && !strcmp(mode, "many-reply-lines")) {
         fill(big, 'x', 999);
         big.append('\n');
         for(int i = 0; i < 3000; i++)
            must_write(1, big.get(), big.length());
         must_write(1, "### 500\n");
      } else if(command.begins_with("#LIST")) {
         const char *marker = 0;
         for(const char *s = line.get(); (s = strstr(s, "echo '")) != 0; s += 6)
            marker = s + 6;
         xstring end;
         if(marker)
            end.nset(marker, static_cast<int>(strcspn(marker, "'")));
         if(!strcmp(mode, "pty-line")) {
            fill(big, 'x', 100000);
            must_write(2, big.get(), big.length());
         } else {
            must_write(1, "-rw-r--r-- 1 u g 5 Jan  1  2020 a\n");
            if(!strcmp(mode, "list-long-name")) {
               fill(big, 'n', NAME_LIMIT + 1);
               must_write(1, "-rw-r--r-- 1 u g 5 Jan  1  2020 ");
               must_write(1, big.get(), big.length());
               must_write(1, "\n");
            }
            must_write(1, "-rw-r--r-- 1 u g 5 Jan  1  2020 b\n");
            must_write(1, end.get());
            must_write(1, "\n");
         }
      } else if(command.length() > 0) {
         must_write(1, "### 000\n");
      }
      command.set("");
   }
   return 0;
}

// ---------------------------------------------------------------------------
// The client side
// ---------------------------------------------------------------------------

static const int TIMED_OUT = -1000;

struct Result {
   int code;
   xstring err;
   xstring data;
   Result() : code(TIMED_OUT) { err.set(""); data.set(""); }
};

static double now()
{
   struct timeval tv;
   gettimeofday(&tv, 0);
   return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6;
}

static void step()
{
   SMTask::Schedule();
   usleep(100);
}

static FileAccess *session(const char *proto, const char *mode)
{
   xstring prog, var;
   prog.setf("'%s' --mock-%s '%s'", self_path, proto, mode);
   var.setf("%s:connect-program", proto);
   ResMgr::Set(var, 0, prog);
   FileAccess *fa = FileAccess::New(proto, "localhost");
   fa->Login("u", "x");
   return fa;
}

static void retrieve(FileAccess *fa, Result &r, double seconds = 8)
{
   fa->Open("f", FA::RETRIEVE);
   Buffer buf;
   const double deadline = now() + seconds;
   while(now() < deadline) {
      step();
      const int res = fa->Read(&buf, 0x100000);
      if(res > 0) {
         buf.SpaceAdd(res);
         continue;
      }
      if(res == FA::DO_AGAIN)
         continue;
      r.code = res;
      if(res < 0)
         r.err.set(fa->StrError(res));
      break;
   }
   const char *b;
   int len;
   buf.Get(&b, &len);
   if(len > 0)
      r.data.nset(b, len);
}

// The end of an operation that gives no data (cd, rm).
static void finish(FileAccess *fa, Result &r, double seconds = 8)
{
   const double deadline = now() + seconds;
   while(now() < deadline) {
      step();
      const int res = fa->Done();
      if(res == FA::DO_AGAIN || res == FA::IN_PROGRESS)
         continue;
      r.code = res;
      if(res < 0)
         r.err.set(fa->StrError(res));
      return;
   }
}

static FileSet *list(FileAccess *fa, Result &r, double seconds = 8)
{
   SMTaskRef<ListInfo> li(fa->MakeListInfo(0));
   const double deadline = now() + seconds;
   while(now() < deadline) {
      step();
      if(li->Error()) {
         r.code = -1;
         r.err.set(li->ErrorText());
         return 0;
      }
      if(li->Done()) {
         r.code = 0;
         return li->GetResult();
      }
   }
   return 0;
}

// The operation ended by itself, with an error that says `what`.
static void check_refused(const Result &r, const char *what)
{
   CHECK(r.code != TIMED_OUT);
   CHECK(r.code < 0);
   CHECK(strstr(r.err, what) != 0);
   if(failures)
      fprintf(stderr, "  %s: code %d, error \"%.200s\", %d bytes of data\n", case_name, r.code, r.err.get(),
              static_cast<int>(r.data.length()));
}

static const char BAD_FORMAT[] = "invalid server response format";
static const char LONG_LINE[] = "line of the server is too long";

static void check_data(const Result &r, size_t size)
{
   CHECK(r.code == 0);
   CHECK(r.data.length() == size);
   size_t wrong = 0;
   for(size_t i = 0; i < r.data.length() && i < size; i++)
      wrong += (r.data[i] != file_byte(i));
   CHECK(wrong == 0);
   if(failures)
      fprintf(stderr, "  %s: code %d, error \"%.200s\", %d bytes\n", case_name, r.code, r.err.get(),
              static_cast<int>(r.data.length()));
}

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

static void *volatile heap_fence;   // keeps the freed memory below it from being given back

// Leaves a marker all over the free part of the heap.
static void fill_heap()
{
   static void *blocks[400];
   const int n = sizeof(blocks) / sizeof(*blocks);
   for(int i = 0; i < n; i++) {
      const size_t size = 2048 + (i % 30) * 4096;
      char *p = static_cast<char *>(malloc(size));
      for(size_t j = 0; j + 8 <= size; j += 8)
         memcpy(p + j, "HEAPMARK", 8);
      blocks[i] = p;
   }
   heap_fence = malloc(64);
   for(int i = 0; i < n; i++)
      free(blocks[i]);
}

static void sftp_length_overflow()
{
   SMTaskRef<FileAccess> fa(session("sftp", "length-overflow"));
   fill_heap();
   Result r;
   retrieve(fa.get_non_const(), r);
   // not one byte that the server did not send
   size_t foreign = 0;
   for(size_t i = 0; i < r.data.length(); i++)
      foreign += (r.data[i] != 'S');
   CHECK(foreign == 0);
   if(foreign) {
      int marks = 0;
      for(size_t i = 0; i + 8 <= r.data.length(); i++)
         marks += !memcmp(r.data.get() + i, "HEAPMARK", 8);
      fprintf(stderr, "  %d bytes the server did not send, %d markers of this program's heap among them\n",
              static_cast<int>(foreign), marks);
   }
   check_refused(r, BAD_FORMAT);
}

// Downloads from a server of the mode `mode`; the error must say `what`.
static void sftp_bad_download(const char *mode, const char *what)
{
   SMTaskRef<FileAccess> fa(session("sftp", mode));
   Result r;
   retrieve(fa.get_non_const(), r);
   check_refused(r, what);
}

static void sftp_bad_listing(const char *mode, const char *what)
{
   SMTaskRef<FileAccess> fa(session("sftp", mode));
   Result r;
   Ref<FileSet> set(list(fa.get_non_const(), r));
   check_refused(r, what);
}

static void sftp_bad_chdir(const char *mode, const char *what)
{
   SMTaskRef<FileAccess> fa(session("sftp", mode));
   Result r;
   fa->Chdir("/d", true);
   finish(fa.get_non_const(), r);
   check_refused(r, what);
}

static void sftp_length_huge() { sftp_bad_download("length-huge", BAD_FORMAT); }
static void sftp_length_negative() { sftp_bad_download("length-negative", BAD_FORMAT); }
static void sftp_string_length() { sftp_bad_listing("string-length", BAD_FORMAT); }
static void sftp_handle_length() { sftp_bad_download("handle-length", BAD_FORMAT); }
static void sftp_version_short() { sftp_bad_chdir("version-short", BAD_FORMAT); }
static void sftp_ace_count() { sftp_bad_chdir("ace-count", BAD_FORMAT); }
static void sftp_extended_count() { sftp_bad_chdir("extended-count", BAD_FORMAT); }
static void sftp_data_too_long() { sftp_bad_download("data-too-long", BAD_FORMAT); }
static void sftp_attrs_for_open() { sftp_bad_download("attrs-for-open", BAD_FORMAT); }
static void sftp_data_for_readdir() { sftp_bad_listing("data-for-readdir", BAD_FORMAT); }
static void sftp_name_for_read() { sftp_bad_download("name-for-read", BAD_FORMAT); }
static void sftp_pty_line_stack() { sftp_bad_listing("pty-line-stack", LONG_LINE); }
static void sftp_pty_line_endless() { sftp_bad_listing("pty-line-endless", LONG_LINE); }
static void sftp_greeting_pty_line() { sftp_bad_listing("greeting-pty-line", LONG_LINE); }

static FileSet *sftp_list(const char *mode, Result &r)
{
   SMTaskRef<FileAccess> fa(session("sftp", mode));
   FileSet *set = list(fa.get_non_const(), r, 30);
   CHECK(r.code == 0 && set != 0);
   if(r.code != 0 || !set)
      fprintf(stderr, "  %s: code %d, error \"%.200s\"\n", case_name, r.code, r.err.get());
   return set;
}

static void sftp_longname_stack()
{
   Result r;
   Ref<FileSet> set(sftp_list("longname-stack", r));
   CHECK(set && set->FindByName("f"));
}

static void sftp_name_too_long()
{
   Result r;
   Ref<FileSet> set(sftp_list("name-too-long", r));
   if(!set)
      return;
   CHECK(set->count() == 2 && set->FindByName("a") && set->FindByName("b"));
   CHECK(set->HasRejectedLines());
}

static void sftp_name_at_limit()
{
   Result r;
   Ref<FileSet> set(sftp_list("name-at-limit", r));
   if(!set)
      return;
   CHECK(set->count() == 3);
   CHECK(!set->HasRejectedLines());
}

static void sftp_home_too_long()
{
   SMTaskRef<FileAccess> fa(session("sftp", "home-too-long"));
   Result r;
   Ref<FileSet> set(list(fa.get_non_const(), r));
   CHECK(r.code == 0);
   CHECK(xstrlen(fa->GetHome()) <= NAME_LIMIT);
}

static void sftp_symlink_too_long()
{
   Result r;
   Ref<FileSet> set(sftp_list("symlink-too-long", r));
   if(!set)
      return;
   const FileInfo *fi = set->FindByName("l");
   CHECK(fi != 0);
   CHECK(!fi || xstrlen(fi->symlink) <= NAME_LIMIT);
}

static void sftp_negative_size()
{
   Result r;
   Ref<FileSet> set(sftp_list("negative-size", r));
   if(!set)
      return;
   const FileInfo *fi = set->FindByName("f");
   CHECK(fi != 0);
   CHECK(!fi || !(fi->defined & fi->SIZE) || fi->size >= 0);
}

static void sftp_many_names()
{
   Result r;
   Ref<FileSet> set(sftp_list("many-names", r));
   CHECK(set && set->count() == 5000);
}

static void sftp_data_sized(const char *mode, const char *size_read, size_t size)
{
   ResMgr::Set("sftp:size-read", 0, size_read);
   SMTaskRef<FileAccess> fa(session("sftp", mode));
   Result r;
   retrieve(fa.get_non_const(), r, 40);
   check_data(r, size);
}

static void sftp_data_1m() { sftp_data_sized("data-1m", "1M", (3u << 20) + 5); }
static void sftp_data_17m() { sftp_data_sized("data-17m", "17M", (17u << 20) + 100); }
static void sftp_size_read_huge() { sftp_data_sized("plain", "100G", 1000); }

static void sftp_bare_status()
{
   SMTaskRef<FileAccess> fa(session("sftp", "plain"));
   Result ok, gone;
   fa->Remove("there");
   finish(fa.get_non_const(), ok);
   CHECK(ok.code == 0);
   fa->Close();
   fa->Remove("gone");
   finish(fa.get_non_const(), gone);
   check_refused(gone, "No such file");
}

static void sftp_attributes(const char *mode)
{
   SMTaskRef<FileAccess> fa(session("sftp", mode));
   Result cd;
   fa->Chdir("/d", true);
   finish(fa.get_non_const(), cd);
   CHECK(cd.code == 0);
   fa->Close();
   Result r;
   Ref<FileSet> set(list(fa.get_non_const(), r));
   CHECK(r.code == 0);
   CHECK(set && set->count() == 2 && set->FindByName("a") && set->FindByName("b"));
}

static void sftp_attributes_v3() { sftp_attributes("attributes-v3"); }
static void sftp_attributes_v4() { sftp_attributes("attributes-v4"); }

static void sftp_long_lines_legit()
{
   Result r;
   Ref<FileSet> set(sftp_list("long-lines-legit", r));
   CHECK(set && set->FindByName("a"));
}

static void fish_bad(const char *mode)
{
   SMTaskRef<FileAccess> fa(session("fish", mode));
   Result r;
   Ref<FileSet> set(list(fa.get_non_const(), r));
   check_refused(r, LONG_LINE);
}

static void fish_greeting_line() { fish_bad("greeting-line"); }
static void fish_reply_endless() { fish_bad("reply-endless"); }
static void fish_reply_line() { fish_bad("reply-line"); }
static void fish_pty_line() { fish_bad("pty-line"); }

static void fish_listing(const char *mode, bool rejected)
{
   SMTaskRef<FileAccess> fa(session("fish", mode));
   Result r;
   Ref<FileSet> set(list(fa.get_non_const(), r));
   CHECK(r.code == 0 && set);
   if(!set) {
      fprintf(stderr, "  %s: code %d, error \"%.200s\"\n", case_name, r.code, r.err.get());
      return;
   }
   CHECK(set->count() == 2 && set->FindByName("a") && set->FindByName("b"));
   CHECK(set->HasRejectedLines() == rejected);
}

static void fish_long_name() { fish_listing("list-long-name", true); }
static void fish_long_lines_legit() { fish_listing("long-lines-legit", false); }

// A home directory of many lines, none of which is too long.
static void fish_home_too_long()
{
   SMTaskRef<FileAccess> fa(session("fish", "home-long"));
   Result r;
   Ref<FileSet> set(list(fa.get_non_const(), r));
   CHECK(r.code == 0 && set);
   CHECK(xstrlen(fa->GetHome()) <= NAME_LIMIT);
}

// Reply lines without end: what is kept of them has a limit.
static void fish_many_reply_lines()
{
   SMTaskRef<FileAccess> fa(session("fish", "many-reply-lines"));
   fa->Chdir("d");
   Result r;
   finish(fa.get_non_const(), r);
   CHECK(r.code != TIMED_OUT && r.code < 0);
   CHECK(r.err.length() > 0 && r.err.length() <= (1u << 20) + 0x20000);
}

// The parser of "ls -l" lines, which SFTP, FISH and FTP share.
static void ls_long_line()
{
   static const char head[] = "-rw-r--r-- 1 u g 5 Jan  1  2020 ";
   xstring line;
   fill(line, 'n', 12 << 20);
   memcpy(line.get_non_const(), head, sizeof(head) - 1);
   Ref<FileInfo> fi(FileInfo::parse_ls_line(line, line.length(), "GMT"));
   CHECK(fi && xstrlen(fi->name) == line.length() - (sizeof(head) - 1));
}

static void ls_line_length()
{
   static const char text[] = "-rw-r--r-- 1 u g 5 Jan  1  2020 f\nthe rest of a listing\n";
   const int len = static_cast<int>(strchr(text, '\n') - text);
   Ref<FileInfo> fi(FileInfo::parse_ls_line(text, len, "GMT"));
   CHECK(fi && !strcmp(fi->name, "f"));
   CHECK(fi && static_cast<int>(xstrlen(fi->longname)) == len);
}

static void ls_negative_size()
{
   Ref<FileInfo> fi(FileInfo::parse_ls_line("-rw-r--r-- 1 u -2 Jan  1  2020 f", "GMT"));
   CHECK(fi && (!(fi->defined & fi->SIZE) || fi->size >= 0));
}

static void listed_name_too_long()
{
   FileSet set;
   xstring name;
   fill(name, 'n', NAME_LIMIT);
   set.AddListed(new FileInfo(name));
   CHECK(set.count() == 1 && !set.HasRejectedLines());
   fill(name, 'm', NAME_LIMIT + 1);
   set.AddListed(new FileInfo(name));
   CHECK(set.count() == 1);
   CHECK(set.HasRejectedLines());

   FileSet links;
   FileInfo *fi = new FileInfo("l");
   fi->SetSymlink(name);
   links.AddListed(fi);
   CHECK(links.count() == 0 && links.HasRejectedLines());
}

// ---------------------------------------------------------------------------
// The FTP server, on the loopback address: a process of its own with blocking
// sockets. It is killed with the case that started it.
// ---------------------------------------------------------------------------

static const char FTP_FILE[] = "hello from the mock\n";

static int listen_loopback(int *port)
{
   const int fd = socket(AF_INET, SOCK_STREAM, 0);
   struct sockaddr_in sa;
   memset(&sa, 0, sizeof(sa));
   sa.sin_family = AF_INET;
   sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
   socklen_t len = sizeof(sa);
   if(fd < 0 || bind(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof(sa)) != 0 || listen(fd, 8) != 0
      || getsockname(fd, reinterpret_cast<struct sockaddr *>(&sa), &len) != 0) {
      perror("listen");
      _exit(3);
   }
   *port = ntohs(sa.sin_port);
   return fd;
}

static int accept_within(int lfd, int seconds)
{
   struct pollfd p = { lfd, POLLIN, 0 };
   if(poll(&p, 1, seconds * 1000) != 1)
      return -1;
   return accept(lfd, 0, 0);
}

// A line without its end. Only the start of a long one is kept.
static bool net_line(int fd, xstring &line)
{
   line.set("");
   char c;
   while(read_all(fd, &c, 1)) {
      if(c == '\n') {
         line.chomp('\r');
         return true;
      }
      if(line.length() < 4096)
         line.append(c);
   }
   return false;
}

static bool put(int fd, const char *s) { return write_all(fd, s, strlen(s)); }

// `head`, `n` times the byte `c`, `tail`.
static bool put_long(int fd, const char *head, char c, size_t n, const char *tail)
{
   xstring big;
   fill(big, c, n);
   return put(fd, head) && write_all(fd, big.get(), big.length()) && put(fd, tail);
}

static const size_t HUGE_LINE = 12u << 20;   // more than a stack holds

// Where 12 MiB would take too long to get through: a smaller stack, and a text
// which is larger than that.
static const size_t LONG_TEXT = 512u << 10;
static void small_stack()
{
   struct rlimit limit = { 256u << 10, 256u << 10 };
   setrlimit(RLIMIT_STACK, &limit);
}

class FtpMock {
   const char *mode;
   int lfd;
   int ctl;
   int data_lfd;
   int data_fd;     // through the proxy: the connection which CONNECT opened

   bool is(const char *m) const { return !strcmp(mode, m); }
   bool starts(const char *m) const { return !strncmp(mode, m, strlen(m)); }
   bool reply(const char *s) { return put(ctl, s) && put(ctl, "\r\n"); }

   static void skip_headers(int fd)
   {
      xstring line;
      while(net_line(fd, line) && line.length() > 0) {
      }
   }
   void proxy_answer(int fd)
   {
      if(is("proxy-bare-lf"))
         put(fd, "HTTP/1.0 200 OK\nX-Mock: 1\n\n");
      else if(is("proxy-line-endless"))
         put_long(fd, "HTTP/1.0 200 OK\r\nX-Mock: ", 'x', 200000, "");
      else if(is("proxy-line-stack"))
         put_long(fd, "HTTP/1.0 200 OK\r\nX-Mock: ", 'x', HUGE_LINE, "\r\n\r\n");
      else
         put(fd, "HTTP/1.0 200 OK\r\nX-Mock: 1\r\n\r\n");
   }

   void greeting()
   {
      if(is("short-lines"))
         put(ctl, "\r\n1\r\n220 mock\r\n");
      else if(is("greeting-endless-line"))
         put_long(ctl, "220 ", 'x', 200000, "");
      else if(is("bare-lf-flood")) {
         xstring text, x;
         text.set("");
         fill(x, 'x', 99);
         x.append('\n');
         for(int i = 0; i < 15000; i++)   // 1.5 MB, and no CR LF
            text.append("220-").append(x);
         write_all(ctl, text.get(), text.length());
      } else if(is("lf-only"))
         put(ctl, "220-first\n220-second\n220 mock\n");
      else if(is("long-lines-legit")) {
         put_long(ctl, "220-", 'x', 60000, "\r\n");
         put(ctl, "220 mock\r\n");
      } else if(is("endless-multiline")) {
         while(put(ctl, "220-again\r\n220-and again\r\n")) {
         }
      } else
         reply("220 mock");
   }

   void feat()
   {
      if(starts("epsv"))
         reply("211-Features:\r\n EPSV\r\n211 End");
      else if(starts("cepr"))
         reply("211-Features:\r\n EPSV\r\n CEPR\r\n211 End");
      else if(is("mlst-facts-stack"))
         put_long(ctl, "211-Features:\r\n MLST ", 'x', HUGE_LINE, "\r\n211 End\r\n");
      else if(is("auth-args-stack"))
         put_long(ctl, "211-Features:\r\n AUTH ", 'x', HUGE_LINE, "\r\n211 End\r\n");
      else if(is("long-lines-legit")) {
         put(ctl, "211-Features:\r\n");
         for(int i = 0; i < 200; i++)
            put(ctl, " X-MOCK-FEATURE\r\n");
         reply("211 End");
      } else
         reply("500 no FEAT");
   }

   void pwd()
   {
      if(is("reply-line-long"))
         put_long(ctl, "257 \"/\" ", 'x', 100000, "\r\n");
      else if(is("pwd-stack"))
         put_long(ctl, "257 \"/", 'x', HUGE_LINE, "\"\r\n");
      else if(is("pwd-home-long")) {
         // no single line is too long: the name holds bare LF
         xstring text, x;
         fill(x, 'x', 99);
         x.append('\n');
         text.set("257 \"/");
         for(int i = 0; i < 2000; i++)
            text.append(x);
         text.append("\"\r\n");
         write_all(ctl, text.get(), text.length());
      } else
         reply("257 \"/\" is the current directory");
   }

   void pasv()
   {
      int port = 0;
      if(starts("proxy"))
         port = 2000;   // through the proxy it is only named
      else {
         if(data_lfd >= 0)
            close(data_lfd);
         data_lfd = listen_loopback(&port);
      }
      const char *host = is("pasv-private") ? "10,1,2,3" : "127,0,0,1";
      xstring msg;
      msg.setf("227 Entering Passive Mode (%s,%d,%d)", host, port / 256, port % 256);
      reply(msg);
      if(starts("proxy")) {
         data_fd = accept_within(lfd, 5);
         if(data_fd >= 0) {
            skip_headers(data_fd);
            proxy_answer(data_fd);
         }
      }
   }

   void epsv()
   {
      if(data_lfd >= 0)
         close(data_lfd);
      int port = 0;
      data_lfd = listen_loopback(&port);
      const int large = port + 0x10000;   // the low 16 bits are the port
      xstring msg;
      if(is("epsv-ok"))
         msg.setf("229 Entering Extended Passive Mode (|||%d|)", port);
      else if(is("epsv-port-large"))
         msg.setf("229 Entering Extended Passive Mode (|||%d|)", large);
      else if(is("cepr-no-paren"))
         msg.setf("229 Entering Extended Passive Mode |1|127.0.0.1|%d|", port);
      else if(is("cepr-port-large"))
         msg.setf("229 Entering Extended Passive Mode (|1|127.0.0.1|%d|)", large);
      else if(is("cepr-port-zero"))
         msg.set("229 Entering Extended Passive Mode (|1|127.0.0.1|0|)");
      else {
         const char *host = is("cepr-bad-address") || is("cepr-bad-address-v6") ? "nonsense"
                            : is("cepr-private") ? "10.1.2.3"
                            : is("cepr-public") ? "192.0.2.7"
                            : is("cepr-reserved") ? "240.0.0.1"
                            : is("cepr-multicast") ? "224.0.0.1"
                            : is("cepr-unique-local") ? "fd00::1"
                                                      : "127.0.0.1";
         const int proto = is("cepr-bad-address-v6") || is("cepr-unique-local") ? 2 : 1;
         msg.setf("229 Entering Extended Passive Mode (|%d|%s|%d|)", proto, host, port);
      }
      reply(msg);
   }

   void transfer(const char *data, size_t size)
   {
      if(!starts("proxy")) {
         if(data_lfd < 0) {
            reply("425 no data connection");
            return;
         }
         reply("150 here it comes");
         data_fd = accept_within(data_lfd, 5);
      } else
         reply("150 here it comes");
      if(data_fd < 0) {
         reply("425 no data connection");
         return;
      }
      write_all(data_fd, data, size);
      close(data_fd);
      data_fd = -1;
      reply("226 done");
   }

   void listing(bool names)
   {
      if(is("short-list-name") && !names) {
         const char junk[] = "?\r\n?\r\n";   // no parser reads it: NLST follows
         transfer(junk, sizeof(junk) - 1);
      } else if(is("short-list-name")) {
         xstring text;
         fill(text, 'n', HUGE_LINE);
         text.append("\r\na\r\n");
         transfer(text.get(), text.length());
      } else {
         const char ok[] = "-rw-r--r-- 1 u g 5 Jan  1  2020 a\r\n";
         transfer(ok, sizeof(ok) - 1);
      }
   }

public:
   FtpMock(const char *m, int l, int c) : mode(m), lfd(l), ctl(c), data_lfd(-1), data_fd(-1) {}
   ~FtpMock()
   {
      if(data_lfd >= 0)
         close(data_lfd);
      if(data_fd >= 0)
         close(data_fd);
   }

   void serve()
   {
      if(starts("proxy")) {
         skip_headers(ctl);
         proxy_answer(ctl);
      }
      greeting();
      xstring line, password;
      while(net_line(ctl, line)) {
         const char *arg = strchr(line, ' ');
         arg = arg ? arg + 1 : "";
         if(line.begins_with("USER ")) {
            if(is("netkey-long"))
               put_long(ctl, "331 encrypt challenge, ", '7', 60000, ", then the password\r\n");
            else if(is("netkey-legit"))
               reply("331 encrypt challenge, 1234567, then the password");
            else if(is("skey-huge"))
               reply("331 S/Key MD5 2000000000 alpha");
            else if(is("skey-legit"))
               reply("331 S/Key MD5 99 alpha");
            else
               reply("331 password");
         } else if(line.begins_with("PASS ")) {
            bool good = true;
            if(is("netkey-legit"))
               good = !strcmp(arg, "6f124aea");   // the challenge under the password "x"
            if(is("skey-legit")) {
               int spaces = 0;
               for(const char *s = arg; *s; s++)
                  spaces += (*s == ' ');
               good = spaces == 5;
            }
            reply(good ? "230 logged in" : "530 wrong password");
         } else if(line.begins_with("FEAT"))
            feat();
         else if(line.begins_with("PWD"))
            pwd();
         else if(line.begins_with("TYPE ") || line.begins_with("OPTS ") || line.begins_with("CEPR "))
            reply("200 done");
         else if(line.begins_with("CWD"))
            reply("250 changed");
         else if(line.begins_with("SIZE ")) {
            if(is("multiline-error-stack"))
               put_long(ctl, "550-no\r\n550 ", 'x', HUGE_LINE, "\r\n");
            else {
               xstring msg;
               msg.setf("213 %d", static_cast<int>(sizeof(FTP_FILE) - 1));
               reply(msg);
            }
         } else if(line.begins_with("MDTM "))
            reply("213 20200101000000");
         else if(line.begins_with("PASV"))
            pasv();
         else if(line.begins_with("EPSV"))
            epsv();
         else if(line.begins_with("RETR ")) {
            if(is("multiline-error-stack"))
               put_long(ctl, "550-no\r\n550 ", 'x', HUGE_LINE, "\r\n");
            else
               transfer(FTP_FILE, sizeof(FTP_FILE) - 1);
         } else if(line.begins_with("LIST"))
            listing(false);
         else if(line.begins_with("NLST"))
            listing(true);
         else if(line.begins_with("REST "))
            reply("350 restarting");
         else if(line.begins_with("ABOR"))
            reply("226 aborted");
         else if(line.begins_with("QUIT")) {
            reply("221 bye");
            break;
         } else
            reply("502 not implemented");
      }
   }
};

// The HTTP server: it asks for a login, and the body of the next reply is the
// line which the client sent for it.
static void serve_http(int fd, const char *mode)
{
   xstring line, auth, long_qop;
   if(!strcmp(mode, "long-qop")) {
      fill(long_qop, 'x', LONG_TEXT);
      static const char head[] = "Digest realm=\"r\", nonce=\"n\", qop=\"";
      memcpy(long_qop.get_non_const(), head, sizeof(head) - 1);
      long_qop.append(",auth\"");
   }
   for(;;) {
      auth.set("");
      if(!net_line(fd, line))
         return;
      do {
         if(line.begins_with("Authorization: "))
            auth.set(line.get() + 15);
         if(!net_line(fd, line))
            return;
      } while(line.length() > 0);
      xstring head;
      if(auth.length() == 0) {
         const char *challenge = long_qop.length() > 0 ? long_qop.get()
                                 : !strcmp(mode, "bare-param") ? "Digest realm=\"r\", nonce=\"n\", stale"
                                 : !strcmp(mode, "no-params") ? "Negotiate abcdef"
                                 : !strcmp(mode, "basic-bare") ? "Basic realm"
                                 : !strcmp(mode, "basic") ? "Basic realm=\"r\""
                                 : !strcmp(mode, "digest") ? "Digest realm=\"r\", nonce=\"n\", qop=\"auth\""
                                                           : "Digest qop=\"auth\"";
         if(!put(fd, "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: ") || !put(fd, challenge)
            || !put(fd, "\r\nContent-Length: 0\r\n\r\n"))
            return;
      } else {
         head.setf("HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n", static_cast<int>(auth.length()));
         if(!put(fd, head) || !put(fd, auth))
            return;
      }
   }
}

static int start_server(const char *proto, const char *mode)
{
   int port = 0;
   const int lfd = listen_loopback(&port);
   const pid_t pid = fork();
   if(pid == 0) {
      prctl(PR_SET_PDEATHSIG, SIGKILL);
      alarm(60);
      const int null = open("/dev/null", O_WRONLY);
      dup2(null, 1);
      for(;;) {
         const int fd = accept(lfd, 0, 0);
         if(fd < 0)
            continue;
         if(!strcmp(proto, "http"))
            serve_http(fd, mode);
         else
            FtpMock(mode, lfd, fd).serve();
         close(fd);
      }
   }
   close(lfd);
   return port;
}

// ---------------------------------------------------------------------------
// FTP and HTTP cases
// ---------------------------------------------------------------------------

static FileAccess *net_session(const char *proto, int port)
{
   char text[16];
   snprintf(text, sizeof(text), "%d", port);
   FileAccess *fa = FileAccess::New(proto, "127.0.0.1", text);
   fa->Login("u", "x");
   return fa;
}

static FileAccess *ftp_session(const char *mode)
{
   if(!strncmp(mode, "epsv", 4) || !strncmp(mode, "cepr", 4))
      ResMgr::Set("ftp:prefer-epsv", 0, "yes");
   if(!strcmp(mode, "auth-args-stack"))
      ResMgr::Set("ftp:ssl-allow", 0, "yes");
   const int port = start_server("ftp", mode);
   if(strncmp(mode, "proxy", 5))
      return net_session("ftp", port);
   xstring proxy;
   proxy.setf("http://127.0.0.1:%d", port);
   ResMgr::Set("ftp:use-hftp", 0, "no");
   ResMgr::Set("ftp:proxy", 0, proxy);
   FileAccess *fa = FileAccess::New("ftp", "ftp.invalid");   // the proxy looks it up
   fa->Login("u", "x");
   return fa;
}

static void ftp_download(const char *mode, double seconds = 8)
{
   SMTaskRef<FileAccess> fa(ftp_session(mode));
   Result r;
   retrieve(fa.get_non_const(), r, seconds);
   CHECK(r.code == 0);
   CHECK(r.data.eq(FTP_FILE));
   if(failures)
      fprintf(stderr, "  %s: code %d, error \"%.200s\", %d bytes\n", case_name, r.code, r.err.get(),
              static_cast<int>(r.data.length()));
}

static void ftp_refused(const char *mode, const char *what)
{
   SMTaskRef<FileAccess> fa(ftp_session(mode));
   Result r;
   retrieve(fa.get_non_const(), r);
   check_refused(r, what);
}

// A reply to EPSV which cannot be used: the error names the reply. (The log
// says "cannot parse ... response".)
static const char BAD_EPSV[] = "max-retries exceeded (229 Entering Extended Passive Mode";

static void ftp_epsv_ok() { ftp_download("epsv-ok"); }
static void ftp_epsv_port_large() { ftp_refused("epsv-port-large", BAD_EPSV); }
static void ftp_cepr_ok() { ftp_download("cepr-ok"); }
static void ftp_cepr_no_paren() { ftp_refused("cepr-no-paren", BAD_EPSV); }
static void ftp_cepr_bad_address() { ftp_refused("cepr-bad-address", BAD_EPSV); }
static void ftp_cepr_bad_address_v6() { ftp_refused("cepr-bad-address-v6", BAD_EPSV); }
static void ftp_cepr_port_large() { ftp_refused("cepr-port-large", BAD_EPSV); }
static void ftp_cepr_port_zero() { ftp_refused("cepr-port-zero", BAD_EPSV); }
// An address which the server may not name: the peer of the control
// connection is used, with the port of the reply.
static void ftp_cepr_private() { ftp_download("cepr-private"); }
static void ftp_cepr_public() { ftp_download("cepr-public"); }
static void ftp_cepr_reserved() { ftp_download("cepr-reserved"); }
static void ftp_cepr_multicast() { ftp_download("cepr-multicast"); }
static void ftp_cepr_unique_local() { ftp_download("cepr-unique-local"); }
static void ftp_pasv_private() { ftp_download("pasv-private"); }

static void ftp_short_lines() { ftp_download("short-lines"); }
static void ftp_greeting_endless_line() { ftp_refused("greeting-endless-line", LONG_LINE); }
static void ftp_reply_line_long() { ftp_refused("reply-line-long", LONG_LINE); }
static void ftp_bare_lf_flood() { ftp_refused("bare-lf-flood", LONG_LINE); }
static void ftp_pwd_stack() { ftp_refused("pwd-stack", LONG_LINE); }
static void ftp_mlst_facts_stack() { ftp_refused("mlst-facts-stack", LONG_LINE); }
static void ftp_auth_args_stack() { ftp_refused("auth-args-stack", LONG_LINE); }
static void ftp_multiline_error_stack() { ftp_refused("multiline-error-stack", LONG_LINE); }

static void ftp_pwd_home_too_long()
{
   SMTaskRef<FileAccess> fa(ftp_session("pwd-home-long"));
   Result r;
   retrieve(fa.get_non_const(), r);
   CHECK(r.code == 0 && r.data.eq(FTP_FILE));
   CHECK(xstrlen(fa->GetHome()) <= NAME_LIMIT);
}

static void ftp_long_lines_legit() { ftp_download("long-lines-legit"); }
// A server which ends its lines with a bare LF: it is waited for 5 seconds.
static void ftp_lf_only_greeting() { ftp_download("lf-only", 20); }

// A reply which never ends must not keep the event loop from returning.
static void ftp_endless_multiline()
{
   SMTaskRef<FileAccess> fa(ftp_session("endless-multiline"));
   fa->Open("f", FA::RETRIEVE);
   const double start = now();
   int steps = 0;
   while(now() < start + 2) {
      step();
      steps++;
   }
   CHECK(steps > 100);
}

static void ftp_netkey_long_challenge() { ftp_download("netkey-long"); }
static void ftp_netkey_legit() { ftp_download("netkey-legit"); }
static void ftp_skey_huge_sequence() { ftp_download("skey-huge"); }
static void ftp_skey_legit() { ftp_download("skey-legit"); }

// A path of names which listings gave.
static void ftp_deep_path()
{
   small_stack();
   SMTaskRef<FileAccess> fa(ftp_session("plain"));
   xstring path;
   fill(path, 'd', LONG_TEXT);
   path.get_non_const()[0] = '/';
   fa->Chdir(path);
   Result r;
   finish(fa.get_non_const(), r, 30);
   CHECK(r.code == 0);
   fa->Close();
}

static void ftp_proxy_legit() { ftp_download("proxy"); }
static void ftp_proxy_bare_lf() { ftp_download("proxy-bare-lf"); }
static void ftp_proxy_line_endless() { ftp_refused("proxy-line-endless", LONG_LINE); }
static void ftp_proxy_line_stack() { ftp_refused("proxy-line-stack", LONG_LINE); }

// A short listing (NLST) with a name which no stack holds.
static void ftp_short_list_name()
{
   SMTaskRef<FileAccess> fa(ftp_session("short-list-name"));
   Result r;
   Ref<FileSet> set(list(fa.get_non_const(), r, 30));
   CHECK(r.code == 0 && set);
   if(!set) {
      fprintf(stderr, "  %s: code %d, error \"%.200s\"\n", case_name, r.code, r.err.get());
      return;
   }
   CHECK(set->count() == 1 && set->FindByName("a"));
   CHECK(set->HasRejectedLines());
}

// What "ls" makes of the lines of an FTP listing. The listing is put into the
// cache: all of it is there at once.
static void dir_list(const xstring &listing, bool color, xstring &out)
{
   ResMgr::Set("cache:enable", 0, "yes");
   ResMgr::Set("cache:size", 0, "100M");
   SMTaskRef<FileAccess> fa(net_session("ftp", 1));
   FileAccess::cache->Add(fa, "", FA::LONG_LIST, FA::OK, listing.get(), static_cast<int>(listing.length()));
   SMTaskRef<DirList> dl(fa->MakeDirList(new ArgV("ls")));
   dl->UseColor(color);
   out.set("");
   const double deadline = now() + 8;
   while(now() < deadline && !dl->Eof()) {
      step();
      const char *b;
      int len;
      dl->Get(&b, &len);
      if(b && len > 0) {
         out.append(b, len);
         dl->Skip(len);
      }
   }
   CHECK(dl->Eof());
}

static void dir_list_long(const char *head, const char *tail, bool color)
{
   xstring listing, out;
   fill(listing, 'n', HUGE_LINE);
   memcpy(listing.get_non_const(), head, strlen(head));
   listing.append(tail);
   dir_list(listing, color, out);
   CHECK(out.length() >= HUGE_LINE - strlen(head));
}

static void ftp_ls_eplf_line() { dir_list_long("+r,s5,\t", "\r\n", false); }
static void ftp_ls_plain_line() { dir_list_long("x", "\r\n", false); }
static void ftp_ls_color_line() { dir_list_long("-rw-r--r-- 1 u g 5 Jan  1  2020 ", "\r\n", true); }

static void ftp_ls_formats()
{
   xstring listing, out;
   listing.set("+r,s280,\teplf.txt\ntype=file;size=5;modify=20200101000000; mlsd.txt\n"
               "-rw-r--r-- 1 u g 5 Jan  1  2020 long.txt\nsome other line\n");
   dir_list(listing, false, out);
   CHECK(strstr(out, "eplf.txt\r\n") != 0);
   CHECK(strstr(out, "mlsd.txt\r\n") != 0 && !strstr(out, "type=file"));
   CHECK(strstr(out, "-rw-r--r-- 1 u g 5 Jan  1  2020 long.txt\n") != 0);
   CHECK(strstr(out, "some other line\n") != 0);
   // with colours the name of an "ls" line is set apart from the rest
   xstring again;
   dir_list(listing, true, again);
   CHECK(strstr(again, "-rw-r--r-- 1 u g 5 Jan  1  2020 ") != 0 && strstr(again, "long.txt") != 0);
}

// With modules the address checks are in a library which this program does not
// link (that would change the order in which the libraries are torn down).
#ifndef WITH_MODULES
static sockaddr_u address(const char *text)
{
   sockaddr_u a;
   void *dst;
   if(strchr(text, ':')) {
      a.sa.sa_family = AF_INET6;
      dst = &a.in6.sin6_addr;
   } else {
      a.sa.sa_family = AF_INET;
      dst = &a.in.sin_addr;
   }
   CHECK(inet_pton(a.sa.sa_family, text, dst) == 1);
   return a;
}

// Which address a server may name for a data connection, for the peers which a
// test on the loopback cannot have.
static void ftp_data_address_rules()
{
   static const struct {
      const char *data, *peer;
      bool match_peer, bad;
   } rows[] = {
      { "198.51.100.1", "203.0.113.9", true, false },   // another public host
      { "192.168.1.5", "10.0.0.1", true, false },       // another private one
      { "192.168.1.5", "203.0.113.9", true, true },
      { "203.0.113.9", "10.0.0.1", true, true },        // behind NAT
      { "192.168.1.5", "203.0.113.9", false, false },   // ftp:fix-pasv-address no
      { "127.0.0.1", "203.0.113.9", true, true },
      { "127.0.0.1", "127.0.0.1", true, false },
      { "127.0.0.2", "203.0.113.9", false, true },
      { "0.1.2.3", "203.0.113.9", false, true },
      { "224.0.0.1", "203.0.113.9", false, true },
      { "240.0.0.1", "203.0.113.9", false, true },
      { "2001:db8::1", "2001:db8::2", true, false },
      { "fd00::1", "2001:db8::2", true, true },         // unique local
      { "fc00::1", "2001:db8::2", true, true },
      { "2001:db8::1", "fd00::2", true, true },
      { "fc00::1", "fd00::2", true, false },
      { "fe80::1", "fd00::2", true, false },
      { "fd00::1", "2001:db8::2", false, false },
      { "::1", "2001:db8::2", true, true },
      { "::", "2001:db8::2", false, true },
      { "ff02::1", "2001:db8::2", false, true },
      { "::ffff:203.0.113.9", "203.0.113.9", false, true },
      { "10.0.0.2", "::ffff:10.0.0.1", true, false },
      { "203.0.113.9", "::ffff:10.0.0.1", true, true },
   };
   for(size_t i = 0; i < sizeof(rows) / sizeof(*rows); i++) {
      const bool bad = address(rows[i].data).is_bad_data_address(address(rows[i].peer), rows[i].match_peer);
      CHECK(bad == rows[i].bad);
      if(bad != rows[i].bad)
         fprintf(stderr, "  %s: %s from %s\n", case_name, rows[i].data, rows[i].peer);
   }
}
#endif

// ---------------------------------------------------------------------------
// HTTP authentication
// ---------------------------------------------------------------------------

static void http_get(const char *mode, Result &r)
{
   SMTaskRef<FileAccess> fa(net_session("http", start_server("http", mode)));
   retrieve(fa.get_non_const(), r);
   if(!r.data.begins_with("Basic ") && !r.data.begins_with("Digest "))
      fprintf(stderr, "  %s: code %d, error \"%.200s\", data \"%.100s\"\n", case_name, r.code, r.err.get(),
              r.data.get());
}

// The parameters before the one without "=" are used.
static void http_auth_bare_param()
{
   Result r;
   http_get("bare-param", r);
   CHECK(r.code == 0 && r.data.begins_with("Digest "));
   CHECK(strstr(r.data, "realm=\"r\"") != 0 && strstr(r.data, "nonce=\"n\"") != 0);
}

static void http_auth_no_params()
{
   Result r;
   http_get("no-params", r);
   CHECK(r.code != TIMED_OUT && r.code < 0);
}

static void http_auth_basic_bare()
{
   Result r;
   http_get("basic-bare", r);
   CHECK(r.code == 0 && r.data.eq("Basic dTp4"));
}

static void http_auth_basic()
{
   Result r;
   http_get("basic", r);
   CHECK(r.code == 0 && r.data.eq("Basic dTp4"));
}

static void http_auth_digest()
{
   Result r;
   http_get("digest", r);
   CHECK(r.code == 0 && r.data.begins_with("Digest ") && strstr(r.data, "qop=auth") != 0);
}

// A list of protection qualities which no stack holds.
static void http_auth_long_qop()
{
   small_stack();
   Result r;
   http_get("long-qop", r);
   CHECK(r.code == 0 && r.data.begins_with("Digest ") && strstr(r.data, "qop=auth") != 0);
}

static void http_auth_digest_no_realm()
{
   Result r;
   http_get("digest-no-realm", r);
   CHECK(r.code != TIMED_OUT && r.code < 0);
}

// ---------------------------------------------------------------------------
// Names and URLs which came from a server, and output to stdout
// ---------------------------------------------------------------------------

static void url_long_protocol()
{
   xstring proto;
   fill(proto, 'h', HUGE_LINE);
   CHECK(!url::dir_needs_trailing_slash(proto));
   CHECK(url::dir_needs_trailing_slash("http") && url::dir_needs_trailing_slash("HTTPS:x"));
   CHECK(!url::dir_needs_trailing_slash("ftp") && !url::dir_needs_trailing_slash("httpx"));
}

// url_file() of its own result.
static void url_file_of_long_url()
{
   xstring name;
   fill(name, 'n', HUGE_LINE);
   const char *first = url_file("ftp://h/d", name);
   const size_t len = strlen(first);
   CHECK(strlen(url_file(first, "f")) == len + 2);
}

static void output_name_long()
{
   xstring name;
   fill(name, 'n', HUGE_LINE);
   CHECK(strlen(output_file_name(name, 0, true, 0, false)) == name.length());
}

class NullJob : public Job {
public:
   int Do() { return STALL; }
   int Done() { return 0; }
};

static void stdout_long_output()
{
   xstring text;
   fill(text, 'n', HUGE_LINE);
   text.append('\n');
   CHECK(freopen("/dev/null", "w", stdout) != 0);
   SMTaskRef<NullJob> job(new NullJob);
   SMTaskRef<IOBuffer> out(new IOBuffer_STDOUT(job.get_non_const()));
   out->Put(text.get(), static_cast<int>(text.length()));
   CHECK(out->Size() == 0);
}

struct Case {
   const char *name;
   void (*run)();
};

static const Case cases[] = {
#define CASE(f) { #f, f }
   CASE(sftp_length_overflow), CASE(sftp_length_huge), CASE(sftp_length_negative), CASE(sftp_string_length),
   CASE(sftp_handle_length), CASE(sftp_version_short), CASE(sftp_ace_count), CASE(sftp_extended_count),
   CASE(sftp_data_too_long), CASE(sftp_attrs_for_open), CASE(sftp_data_for_readdir), CASE(sftp_name_for_read),
   CASE(sftp_pty_line_stack), CASE(sftp_pty_line_endless), CASE(sftp_greeting_pty_line),
   CASE(sftp_longname_stack), CASE(sftp_name_too_long), CASE(sftp_home_too_long), CASE(sftp_symlink_too_long),
   CASE(sftp_negative_size),
   CASE(fish_greeting_line), CASE(fish_reply_endless), CASE(fish_reply_line), CASE(fish_pty_line),
   CASE(fish_long_name), CASE(fish_home_too_long), CASE(fish_many_reply_lines),
   CASE(ls_long_line), CASE(ls_line_length), CASE(ls_negative_size), CASE(listed_name_too_long),
   CASE(ftp_epsv_port_large), CASE(ftp_cepr_no_paren), CASE(ftp_cepr_bad_address), CASE(ftp_cepr_bad_address_v6),
   CASE(ftp_cepr_port_large), CASE(ftp_cepr_port_zero), CASE(ftp_cepr_private), CASE(ftp_cepr_public),
   CASE(ftp_cepr_reserved), CASE(ftp_cepr_multicast), CASE(ftp_cepr_unique_local),
   CASE(ftp_short_lines), CASE(ftp_greeting_endless_line), CASE(ftp_reply_line_long), CASE(ftp_bare_lf_flood),
   CASE(ftp_pwd_stack), CASE(ftp_pwd_home_too_long), CASE(ftp_mlst_facts_stack), CASE(ftp_auth_args_stack),
   CASE(ftp_multiline_error_stack), CASE(ftp_netkey_long_challenge), CASE(ftp_skey_huge_sequence),
   CASE(ftp_deep_path), CASE(ftp_proxy_bare_lf), CASE(ftp_proxy_line_endless), CASE(ftp_proxy_line_stack),
   CASE(ftp_short_list_name), CASE(ftp_ls_eplf_line), CASE(ftp_ls_plain_line), CASE(ftp_ls_color_line),
   CASE(http_auth_bare_param), CASE(http_auth_no_params), CASE(http_auth_basic_bare), CASE(http_auth_long_qop),
   CASE(url_long_protocol), CASE(url_file_of_long_url), CASE(output_name_long), CASE(stdout_long_output),
   // what a valid server may send
   CASE(sftp_name_at_limit), CASE(sftp_many_names), CASE(sftp_data_1m), CASE(sftp_data_17m),
   CASE(sftp_size_read_huge), CASE(sftp_bare_status), CASE(sftp_attributes_v3), CASE(sftp_attributes_v4),
   CASE(sftp_long_lines_legit), CASE(fish_long_lines_legit),
   CASE(ftp_epsv_ok), CASE(ftp_cepr_ok), CASE(ftp_pasv_private), CASE(ftp_long_lines_legit),
   CASE(ftp_lf_only_greeting), CASE(ftp_endless_multiline), CASE(ftp_netkey_legit), CASE(ftp_skey_legit),
   CASE(ftp_proxy_legit), CASE(ftp_ls_formats), CASE(http_auth_basic), CASE(http_auth_digest),
   CASE(http_auth_digest_no_realm),
#ifndef WITH_MODULES
   CASE(ftp_data_address_rules),
#endif
#undef CASE
};

int main(int argc, char **argv)
{
   signal(SIGPIPE, SIG_IGN);
   if(argc >= 3 && !strcmp(argv[1], "--mock-sftp")) {
      SftpMock server(argv[2]);
      while(server.step()) {
      }
      return 0;
   }
   if(argc >= 3 && !strcmp(argv[1], "--mock-fish"))
      return mock_fish(argv[2]);
   // for a run of lftp itself against a mock server: "--serve ftp <mode>"
   // prints the port and serves until it is killed
   if(argc >= 4 && !strcmp(argv[1], "--serve")) {
      printf("%d\n", start_server(argv[2], argv[3]));
      fflush(stdout);
      pause();
      return 0;
   }

   const ssize_t n = readlink("/proc/self/exe", self_path, sizeof(self_path) - 1);
   if(n <= 0)
      snprintf(self_path, sizeof(self_path), "%s", argv[0]);

   Log::global = new Log("debug");
   FileAccess::ClassInit();
   ResMgr::Set("net:timeout", 0, "30");
   ResMgr::Set("net:max-retries", 0, "1");
   ResMgr::Set("net:reconnect-interval-base", 0, "1");
   ResMgr::Set("cache:enable", 0, "no");
   ResMgr::Set("file:charset", 0, "UTF-8");
   ResMgr::Set("ftp:ssl-allow", 0, "no");
   ResMgr::Set("ftp:auto-passive-mode", 0, "no");

   int failed = 0;
   for(size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
      if(argc > 1 && strcmp(argv[1], cases[i].name))
         continue;
      fflush(stderr);
      const pid_t pid = fork();
      if(pid == 0) {
         alarm(60);
         limit_memory();
         case_name = cases[i].name;
         cases[i].run();
         exit(failures != 0);
      }
      int status = 0;
      while(waitpid(pid, &status, 0) == -1 && errno == EINTR) {
      }
      if(pid != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0)
         continue;
      failed++;
      if(pid != -1 && WIFSIGNALED(status))
         fprintf(stderr, "FAIL: %s: killed by signal %d\n", cases[i].name, WTERMSIG(status));
      else
         fprintf(stderr, "FAIL: %s: exit status %d\n", cases[i].name, pid == -1 ? -1 : WEXITSTATUS(status));
   }
   if(failed)
      fprintf(stderr, "%d cases failed\n", failed);
   return failed != 0;
}
