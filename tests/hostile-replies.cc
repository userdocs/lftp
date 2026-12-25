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
// The servers are this program itself, run as "ssh" through
// sftp:connect-program and fish:connect-program. Every case runs in a child
// process of its own, so that one crash does not hide the others.
// "hostile-replies <case>" runs one case.

#include <config.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <errno.h>
#include "FileAccess.h"
#include "FileSet.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "buffer.h"
#include "log.h"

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
         if(!strcmp(mode, "reply-endless") || !strcmp(mode, "reply-line")) {
            fill(big, 'x', 100000);
            must_write(1, big.get(), big.length());
            if(!strcmp(mode, "reply-line"))
               must_write(1, "\n### 200\n");
         } else {
            must_write(1, "/home/test\n### 200\n");
         }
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
   CASE(fish_long_name),
   CASE(ls_long_line), CASE(ls_line_length), CASE(ls_negative_size), CASE(listed_name_too_long),
   // what a valid server may send
   CASE(sftp_name_at_limit), CASE(sftp_many_names), CASE(sftp_data_1m), CASE(sftp_data_17m),
   CASE(sftp_size_read_huge), CASE(sftp_bare_status), CASE(sftp_attributes_v3), CASE(sftp_attributes_v4),
   CASE(sftp_long_lines_legit), CASE(fish_long_lines_legit),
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
