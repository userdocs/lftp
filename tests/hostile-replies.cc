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
#include <ifaddrs.h>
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
#include "FileCopy.h"
#include "FileSet.h"
#include "PatternSet.h"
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
#include "private-home.h"
#if !defined(WITH_MODULES)
# include "HttpDir.h"
#endif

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

// Dates for the cases about them.
static const long long NORMAL_DATE = 1577934245;          // 2020-01-02 03:04:05 UTC
static const long long OLD_DATE = -1000000000;            // 1938
static const long long YEAR_10000 = 253402300800LL;       // 10000-01-01
static const long long BEFORE_YEAR_1 = -62167219200LL;    // 0000-01-01

class SftpMock {
   const char *mode;
   int version;
   unsigned long long file_size;
   int listed;

   // The attributes of version 4 and above with a modification time.
   void dated_attrs(Out &o, unsigned long long size, long long mtime) const
   {
      o.u32(1 | 4 | 0x20);   // size, permissions, modification time
      o.u8(1);
      o.u64(size);
      o.u32(0100644u);
      o.u64(static_cast<unsigned long long>(mtime));
   }
   void dated_entry(Out &o, const char *name, long long mtime) const
   {
      o.str(name);
      dated_attrs(o, 5, mtime);
   }
   // An entry with every attribute there is in this version (5 or 6).
   void full_entry(Out &o, const char *name) const
   {
      o.str(name);
      // size, permissions, times, ACL, owner and group, fractions of a second,
      // attribute bits, extended; then what version 6 adds
      unsigned flags = 0x1 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x8000 | 0x80000000u;
      if(version >= 6)
         flags |= 0x800 | 0x1000 | 0x2000 | 0x4000;
      o.u32(flags);
      o.u8(1);                 // a regular file
      o.u64(1234);
      o.str("alice");
      o.str("staff");
      o.u32(0100640u);
      for(int i = 0; i < 4; i++) {          // access, creation, modification, change
         o.u64(static_cast<unsigned long long>(i == 2 ? NORMAL_DATE : NORMAL_DATE - 100));
         o.u32(999999999u);
      }
      o.u32(1);                // one ACL entry
      o.u32(0);
      o.u32(0);
      o.u32(1);
      o.str("everyone@");
      o.u32(0x10);             // attribute bits
      if(version >= 6) {
         o.u32(0xFF);          // which of them are valid
         o.u8(1);              // text hint
         o.str("text/plain");
         o.u32(1);             // link count
         o.str("untranslated");
      }
      o.u32(1);
      o.str("x@mock");
      o.str("value");
   }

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
      } else if(is("longname-long")) {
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
      } else if(is("dates")) {
         name_header(o, id, 7);
         dated_entry(o, "huge", 1LL << 62);
         dated_entry(o, "year10000", YEAR_10000);
         dated_entry(o, "negative", -(1LL << 62));
         dated_entry(o, "year0", BEFORE_YEAR_1);
         dated_entry(o, "unasked", -2);
         dated_entry(o, "normal", NORMAL_DATE);
         dated_entry(o, "old", OLD_DATE);
      } else if(is("attributes-v5") || is("attributes-v6")) {
         name_header(o, id, 2);
         full_entry(o, "a");
         full_entry(o, "b");
      } else if(is("smallest-names-v3") || is("smallest-names-v4")) {
         // as many entries as fit: nothing but an empty name (and, up to
         // version 3, an empty long name) and no attributes
         name_header(o, id, 1000);
         for(int i = 0; i < 1000; i++) {
            o.str("");
            if(version <= 3)
               o.str("");
            o.u32(0);
            if(version >= 4)
               o.u8(1);
         }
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
      if(is("length-mismatch")) {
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
      } else if(is("handle-too-long") || is("handle-at-limit")) {
         xstring h;
         fill(h, 'h', is("handle-at-limit") ? 256 : 257);
         o.u8(FXP_HANDLE);
         o.u32(id);
         o.str(h);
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
      if(is("dates") || is("date-huge") || is("date-10000") || is("date-negative") || is("date-normal")
         || is("smallest-names-v4"))
         version = 4;
      if(is("attributes-v5"))
         version = 5;
      if(is("attributes-v6"))
         version = 6;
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
         if(is("banner"))
            must_write(1, "Welcome to the mock server\n");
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
         if(is("date-huge")) {
            dated_attrs(o, file_size, 1LL << 62);
         } else if(is("date-10000")) {
            dated_attrs(o, file_size, YEAR_10000);
         } else if(is("date-negative")) {
            dated_attrs(o, file_size, -(1LL << 62));
         } else if(is("date-normal")) {
            dated_attrs(o, file_size, NORMAL_DATE);
         } else if(is("date-v3-unasked")) {
            o.u32(1 | 4 | 8);      // size, permissions, access and modification time
            o.u64(file_size);
            o.u32(0100644u);
            o.u32(0);
            o.u32(0xFFFFFFFEu);    // -2
         } else if(is("ace-count")) {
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
         if(is("pty-line-long") || is("pty-line-endless")) {
            xstring line;
            if(is("pty-line-long")) {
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
         if(is("idle-long-line") && arg.ends_with("first")) {
            // when the session has nothing to do any more
            usleep(200000);
            xstring line;
            fill(line, 'x', 100000);
            must_write(2, line.get(), line.length());
         }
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

static void retrieve(FileAccess *fa, Result &r, double seconds = 20)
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
static void finish(FileAccess *fa, Result &r, double seconds = 20)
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

static FileSet *list(FileAccess *fa, Result &r, double seconds = 20)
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

static void sftp_length_mismatch()
{
   SMTaskRef<FileAccess> fa(session("sftp", "length-mismatch"));
   Result r;
   retrieve(fa.get_non_const(), r);
   // not one byte that the server did not send
   size_t foreign = 0;
   for(size_t i = 0; i < r.data.length(); i++)
      foreign += (r.data[i] != 'S');
   CHECK(foreign == 0);
   if(foreign)
      fprintf(stderr, "  %d bytes the server did not send\n", static_cast<int>(foreign));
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
static void sftp_pty_line_long() { sftp_bad_listing("pty-line-long", LONG_LINE); }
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

static void sftp_longname_long()
{
   Result r;
   Ref<FileSet> set(sftp_list("longname-long", r));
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

// ---------------------------------------------------------------------------
// Dates which are none, and other SFTP cases
// ---------------------------------------------------------------------------

static void check_no_date(const FileSet *set, const char *name)
{
   const FileInfo *fi = set->FindByName(name);
   CHECK(fi != 0);
   if(!fi)
      return;
   const bool none = !(fi->defined & fi->DATE) && fi->date.ts == NO_DATE;
   CHECK(none);
   if(!none)
      fprintf(stderr, "  %s: %s has the date %lld\n", case_name, name, static_cast<long long>(fi->date.ts));
}

static void check_date(const FileSet *set, const char *name, long long date)
{
   const FileInfo *fi = set->FindByName(name);
   CHECK(fi != 0);
   CHECK(!fi || ((fi->defined & fi->DATE) && fi->date.ts == date));
}

static void sftp_dates_listing()
{
   Result r;
   Ref<FileSet> set(sftp_list("dates", r));
   if(!set)
      return;
   CHECK(set->count() == 7);
   check_no_date(set, "huge");
   check_no_date(set, "year10000");
   check_no_date(set, "negative");
   check_no_date(set, "year0");
   check_no_date(set, "unasked");
   check_date(set, "normal", NORMAL_DATE);
   check_date(set, "old", OLD_DATE);
   for(int i = 0; i < set->count(); i++) {
      FileInfo *fi = (*set)[i];
      fi->MakeLongName();   // as "ls" shows an entry without the server's line
      CHECK(strstr(fi->longname, fi->name) != 0);
   }
}

// What a download learns about the date of the file.
static void sftp_date(const char *mode, long long expected)
{
   SMTaskRef<FileAccess> fa(session("sftp", mode));
   FileTimestamp date;
   fa->Open("f", FA::RETRIEVE);
   fa->WantDate(&date);
   Result r;
   const double deadline = now() + 20;
   Buffer buf;
   while(now() < deadline) {
      step();
      const int res = fa->Read(&buf, 0x100000);
      if(res > 0) {
         buf.SpaceAdd(res);
         continue;
      }
      if(res == FA::DO_AGAIN || (res == 0 && date.ts == NO_DATE_YET))
         continue;
      r.code = res;
      break;
   }
   CHECK(r.code == 0);
   CHECK(date.ts == expected);
   if(date.ts != expected)
      fprintf(stderr, "  %s: the date is %lld\n", case_name, static_cast<long long>(date.ts));
}

static void sftp_date_huge() { sftp_date("date-huge", NO_DATE); }
static void sftp_date_year_10000() { sftp_date("date-10000", NO_DATE); }
static void sftp_date_negative() { sftp_date("date-negative", NO_DATE); }
static void sftp_date_v3_unasked() { sftp_date("date-v3-unasked", NO_DATE); }
static void sftp_date_normal() { sftp_date("date-normal", NORMAL_DATE); }

static void sftp_handle_too_long() { sftp_bad_download("handle-too-long", BAD_FORMAT); }
static void sftp_handle_at_limit()
{
   SMTaskRef<FileAccess> fa(session("sftp", "handle-at-limit"));
   Result r;
   retrieve(fa.get_non_const(), r);
   check_data(r, 1000);
}

// Text in front of the protocol is not taken for a reply.
static void sftp_banner() { sftp_bad_download("banner", BAD_FORMAT); }

// A line which is too long, on a session with nothing to do: no operation fails
// by it, and the next one connects again.
static void sftp_idle_long_line()
{
   SMTaskRef<FileAccess> fa(session("sftp", "idle-long-line"));
   Result first, second;
   fa->Open("first", FA::REMOVE);
   finish(fa.get_non_const(), first);
   CHECK(first.code == 0);
   fa->Close();
   const double start = now();
   while(now() < start + 2)
      step();
   CHECK(fa->GetErrorCode() == FA::OK);
   fa->Open("second", FA::REMOVE);
   finish(fa.get_non_const(), second);
   CHECK(second.code == 0);
   if(second.code != 0)
      fprintf(stderr, "  %s: code %d, error \"%.200s\"\n", case_name, second.code, second.err.get());
}

static void sftp_full_attributes(const char *mode)
{
   Result r;
   Ref<FileSet> set(sftp_list(mode, r));
   if(!set)
      return;
   CHECK(set->count() == 2);
   static const char *const names[] = { "a", "b" };
   for(int i = 0; i < 2; i++) {
      const FileInfo *fi = set->FindByName(names[i]);
      CHECK(fi != 0);
      if(!fi)
         continue;
      CHECK(fi->size == 1234 && fi->mode == 0640);
      CHECK(fi->date.ts == NORMAL_DATE);
      CHECK(!xstrcmp(fi->user, "alice") && !xstrcmp(fi->group, "staff"));
   }
}

static void sftp_attributes_v5() { sftp_full_attributes("attributes-v5"); }
static void sftp_attributes_v6() { sftp_full_attributes("attributes-v6"); }

// A count of entries of the smallest size there is, per protocol version.
static void sftp_smallest_names(const char *mode)
{
   Result r;
   Ref<FileSet> set(sftp_list(mode, r));
   CHECK(set != 0);
}

static void sftp_smallest_names_v3() { sftp_smallest_names("smallest-names-v3"); }
static void sftp_smallest_names_v4() { sftp_smallest_names("smallest-names-v4"); }

// A shorter time_t cannot hold the dates which some cases pass in.
static const bool LONG_TIME = sizeof(time_t) > 4;

// The text of a date which is none.
static void iso_date_out_of_range()
{
   if(!LONG_TIME)
      return;
   CHECK(!strcmp(TimeDate(static_cast<time_t>(1LL << 62)).IsoDateTime(), "-"));
   CHECK(!strncmp(TimeDate(static_cast<time_t>(NORMAL_DATE)).IsoDateTime(), "2020-01-0", 9));
}

// Dates of "ls -l" lines.
static void ls_date_range()
{
   static const char *const none[] = {
      "-rw-r--r-- 1 u g 5 Jan  1  99999 f",
      "-rw-r--r-- 1 u g 5 Jan  1  2147483647 f",
      "-rw-r--r-- 1 u g 5 Jan  1  -2147483648 f",
      "-rw-r--r-- 1 u g 5 Jan  1  10000 f",
   };
   for(size_t i = 0; i < sizeof(none) / sizeof(*none); i++) {
      Ref<FileInfo> fi(FileInfo::parse_ls_line(none[i], "GMT"));
      const bool no_date = fi && !(fi->defined & fi->DATE) && fi->date.ts == NO_DATE;
      CHECK(no_date);
      if(!no_date)
         fprintf(stderr, "  %s: %s\n", case_name, none[i]);
   }
   // any number as the day: the year is still guessed
   Ref<FileInfo> day(FileInfo::parse_ls_line("-rw-r--r-- 1 u g 5 Dec 2147483647 10:00 f", "GMT"));
   CHECK(day != 0);
   Ref<FileInfo> fi(FileInfo::parse_ls_line("-rw-r--r-- 1 u g 5 Jan  1  2020 f", "GMT"));
   CHECK(fi && (fi->defined & fi->DATE) && fi->date.ts == 1577880000);
   Ref<FileInfo> old(FileInfo::parse_ls_line("-rw-r--r-- 1 u g 5 Jan  1  1938 f", "GMT"));
   CHECK(old && (old->defined & old->DATE) && old->date.ts == -1009800000);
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

static bool listen_v6;           // on ::1 instead of 127.0.0.1
static int note_pipe[2] = { -1, -1 };   // what a mock server was asked to remember

static int listen_loopback(int *port)
{
   const int fd = socket(listen_v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
   struct sockaddr_storage sa;
   memset(&sa, 0, sizeof(sa));
   struct sockaddr_in *in = reinterpret_cast<struct sockaddr_in *>(&sa);
   struct sockaddr_in6 *in6 = reinterpret_cast<struct sockaddr_in6 *>(&sa);
   socklen_t len;
   if(listen_v6) {
      in6->sin6_family = AF_INET6;
      in6->sin6_addr = in6addr_loopback;
      len = sizeof(*in6);
   } else {
      in->sin_family = AF_INET;
      in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      len = sizeof(*in);
   }
   if(fd < 0 || bind(fd, reinterpret_cast<struct sockaddr *>(&sa), len) != 0 || listen(fd, 8) != 0
      || getsockname(fd, reinterpret_cast<struct sockaddr *>(&sa), &len) != 0) {
      perror("listen");
      _exit(3);
   }
   *port = ntohs(listen_v6 ? in6->sin6_port : in->sin_port);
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

static const size_t HUGE_LINE = 12u << 20;   // far longer than a line may be

// Where 12 MiB would take too long to get through: a shorter text, with the
// stack limited to less than it.
static const size_t LONG_TEXT = 512u << 10;
static void limit_stack()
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
   bool has(const char *m) const { return strstr(mode, m) != 0; }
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
      else if(is("proxy-line-long"))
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
      } else if(is("bare-lf-many")) {
         // short lines, nearly 1 MiB in all, and no CR LF
         xstring text;
         text.set("220-first\n");
         for(int i = 0; i < 500000; i++)
            text.append("x\n", 2);
         text.append("220 mock\n");
         write_all(ctl, text.get(), text.length());
      } else if(is("bare-lf-then-crlf"))
         put(ctl, "220-first\n220 mock\n");
      else if(is("lines-200")) {
         for(int i = 0; i < 199; i++)
            put(ctl, "220-line\r\n");
         put(ctl, "220 mock\r\n");
      } else if(is("endless-multiline")) {
         while(put(ctl, "220-again\r\n220-and again\r\n")) {
         }
      } else
         reply("220 mock");
   }

   void feat()
   {
      if(starts("utime"))
         reply("211-Features:\r\n MFMT\r\n211 End");
      else if(has("epsv"))
         reply("211-Features:\r\n EPSV\r\n211 End");
      else if(has("cepr"))
         reply("211-Features:\r\n EPSV\r\n CEPR\r\n211 End");
      else if(is("mlst-facts-long"))
         put_long(ctl, "211-Features:\r\n MLST ", 'x', HUGE_LINE, "\r\n211 End\r\n");
      else if(is("auth-args-long"))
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
      else if(is("pwd-long"))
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
      const char *host = has("pasv-private") ? "10,1,2,3" : "127,0,0,1";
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
      if(has("epsv-ok"))
         msg.setf("229 Entering Extended Passive Mode (|||%d|)", port);
      else if(is("v6-cepr"))
         msg.setf("229 Entering Extended Passive Mode (|2|::1|%d|)", port);
      else if(is("v6-cepr-unique-local"))
         msg.setf("229 Entering Extended Passive Mode (|2|fd00::1|%d|)", port);
      else if(is("v6-cepr-mapped") || is("mapped-cepr"))
         msg.setf("229 Entering Extended Passive Mode (|2|::ffff:127.0.0.1|%d|)", port);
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
      if(is("negative-sizes")) {
         const char nt[] = "01-01-20  10:00AM                   -5 neg\r\n"
                           "01-01-20  10:00AM                    7 pos\r\n";
         transfer(nt, sizeof(nt) - 1);
      } else if(is("short-list-name") && !names) {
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
            if(is("multiline-error-long"))
               put_long(ctl, "550-no\r\n550 ", 'x', HUGE_LINE, "\r\n");
            else {
               xstring msg;
               msg.setf("213 %d", static_cast<int>(sizeof(FTP_FILE) - 1));
               reply(msg);
            }
         } else if(line.begins_with("MDTM "))
            reply(has("month-99") ? "213 20209901000000"
                  : has("year-9999") ? "213 99991231235959"
                                     : "213 20200101000000");
         else if(line.begins_with("MFMT ")) {
            xstring note;
            note.vset(line.get(), "\n", (const char *)0);
            write_all(note_pipe[1], note.get(), note.length());
            reply("213 done");
         } else if(line.begins_with("STOR ")) {
            reply("150 go ahead");
            const int fd = data_lfd >= 0 ? accept_within(data_lfd, 5) : -1;
            if(fd < 0) {
               reply("425 no data connection");
               continue;
            }
            char sink[4096];
            while(read(fd, sink, sizeof(sink)) > 0) {
            }
            close(fd);
            reply("226 done");
         }
         else if(line.begins_with("PASV"))
            pasv();
         else if(line.begins_with("EPSV"))
            epsv();
         else if(line.begins_with("RETR ")) {
            if(is("bare-lf-then-crlf")) {
               // a bare LF inside a line, and its CR LF soon after
               put(ctl, "550 one\n");
               usleep(300000);
               put(ctl, "two\r\n");
            } else if(is("multiline-error-long"))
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
   xstring line, auth, long_qop, many;
   if(!strcmp(mode, "many-params")) {
      // 40 parameters, most of them with a name of 1 KB
      many.set("Digest realm=\"r\", nonce=\"n\", qop=\"auth\"");
      xstring name;
      fill(name, 'p', 1024);
      for(int i = 3; i < 40; i++)
         many.appendf(", %s%02d=1", name.get(), i);
   }
   if(!strcmp(mode, "long-qop")) {
      fill(long_qop, 'x', 60u << 10);   // within the limit for one header line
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
                                 : many.length() > 0 ? many.get()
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

static void serve_reply(int fd, const char *mode);   // the HTTP replies below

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
         else if(!strcmp(proto, "reply"))
            serve_reply(fd, mode);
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
   if(strstr(mode, "epsv") || strstr(mode, "cepr"))
      ResMgr::Set("ftp:prefer-epsv", 0, "yes");
   if(!strcmp(mode, "auth-args-long"))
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

static void ftp_download(const char *mode, double seconds = 20)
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
static void ftp_pwd_long() { ftp_refused("pwd-long", LONG_LINE); }
static void ftp_mlst_facts_long() { ftp_refused("mlst-facts-long", LONG_LINE); }
static void ftp_auth_args_long() { ftp_refused("auth-args-long", LONG_LINE); }
static void ftp_multiline_error_long() { ftp_refused("multiline-error-long", LONG_LINE); }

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
   limit_stack();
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
static void ftp_proxy_line_long() { ftp_refused("proxy-line-long", LONG_LINE); }

// A short listing (NLST) with a very long name.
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

static void dir_list(const xstring &listing, bool color, xstring &out);

// Much text with bare LF: no step of the loop takes long over it.
static void ftp_bare_lf_many()
{
   ResMgr::Set("log:enabled", "debug", "no");   // half a million lines
   SMTaskRef<FileAccess> fa(ftp_session("bare-lf-many"));
   fa->Open("f", FA::RETRIEVE);
   Buffer buf;
   Result r;
   double longest = 0;
   const double deadline = now() + 40;
   while(now() < deadline) {
      const double before = now();
      step();
      const int res = fa->Read(&buf, 0x100000);
      if(now() - before > longest)
         longest = now() - before;
      if(res > 0) {
         buf.SpaceAdd(res);
         continue;
      }
      if(res == FA::DO_AGAIN)
         continue;
      r.code = res;
      break;
   }
   CHECK(r.code == 0);
   CHECK(buf.Size() == static_cast<int>(sizeof(FTP_FILE) - 1));
   CHECK(longest < 10);
   fprintf(stderr, "  %s: longest step %.3f s\n", case_name, longest);
}

// A line with a bare LF inside it stays one line when its CR LF follows, also
// after text which ended its lines with a bare LF.
static void ftp_bare_lf_then_crlf()
{
   SMTaskRef<FileAccess> fa(ftp_session("bare-lf-then-crlf"));
   Result r;
   retrieve(fa.get_non_const(), r);
   check_refused(r, "550 one two");
}

static void ftp_lines_200() { ftp_download("lines-200"); }

// The date which a download learns (MDTM).
static FileTimestamp ftp_date_of(const char *mode)
{
   SMTaskRef<FileAccess> fa(ftp_session(mode));
   FileTimestamp date;
   fa->Open("f", FA::RETRIEVE);
   fa->WantDate(&date);
   Result r;
   const double deadline = now() + 20;
   Buffer buf;
   while(now() < deadline) {
      step();
      const int res = fa->Read(&buf, 0x100000);
      if(res > 0) {
         buf.SpaceAdd(res);
         continue;
      }
      if(res == FA::DO_AGAIN || (res == 0 && date.ts == NO_DATE_YET))
         continue;
      r.code = res;
      break;
   }
   CHECK(r.code == 0);
   fa->Close();
   return date;
}

static void check_mdtm(const char *mode, long long expected)
{
   const FileTimestamp date = ftp_date_of(mode);
   CHECK(date.ts == expected);
   if(date.ts != expected)
      fprintf(stderr, "  %s: the date is %lld\n", case_name, static_cast<long long>(date.ts));
}

static void ftp_mdtm_month_99() { check_mdtm("month-99", NO_DATE); }
static void ftp_mdtm_year_9999() { check_mdtm("year-9999", NO_DATE); }
static void ftp_mdtm_normal() { check_mdtm("plain", 1577836800); }

// The same date as information about a file of a list.
static void ftp_info_date_month_99()
{
   SMTaskRef<FileAccess> fa(ftp_session("month-99"));
   FileSet set;
   FileInfo *fi = new FileInfo("f");
   fi->Need(fi->DATE);
   set.Add(fi);
   fa->GetInfoArray(&set);
   Result r;
   finish(fa.get_non_const(), r);
   CHECK(r.code == 0);
   check_no_date(&set, "f");
   CHECK(set.FindByName("f")->answered); // the name is there all the same
   fa->Close();
}

// The date which a listing gave stays when the server's answer to the question
// for a more exact one is no date.
static void ftp_info_date_keeps_listed()
{
   SMTaskRef<FileAccess> fa(ftp_session("month-99"));
   FileSet set;
   FileInfo *fi = new FileInfo("f");
   fi->SetDate(1577836800, 30);
   fi->Need(fi->DATE);
   set.Add(fi);
   fa->GetInfoArray(&set);
   Result r;
   finish(fa.get_non_const(), r);
   CHECK(r.code == 0);
   const FileInfo *f = set.FindByName("f");
   CHECK(f && f->Has(f->DATE));
   CHECK(f->date.ts == 1577836800 && f->date.ts_prec == 30);
   fa->Close();
}

// Uploads a file with this date to a server which knows MFMT; `sent` are the
// MFMT commands which it got.
static void ftp_upload_dated(time_t date, xstring &sent)
{
   sent.set("");
   CHECK(pipe(note_pipe) == 0);
   {
      SMTaskRef<FileAccess> fa(ftp_session("utime"));
      static const char data[] = "12345";
      fa->Open("f", FA::STORE);
      fa->SetSize(5);
      fa->SetDate(date);
      bool written = false;
      int code = TIMED_OUT;
      const double deadline = now() + 20;
      while(now() < deadline) {
         step();
         if(!written) {
            const int res = fa->Write(data, 5);
            if(res == 5)
               written = true;
            else if(res != FA::DO_AGAIN && res != 0) {
               code = res;
               break;
            }
            continue;
         }
         const int res = fa->StoreStatus();
         if(res == FA::DO_AGAIN || res == FA::IN_PROGRESS)
            continue;
         code = res;
         break;
      }
      CHECK(code == 0);
      fa->Close();
   }
   fcntl(note_pipe[0], F_SETFL, O_NONBLOCK);
   char text[256];
   const ssize_t n = read(note_pipe[0], text, sizeof(text));
   if(n > 0)
      sent.nset(text, static_cast<int>(n));
}

static void check_utime(long long value, const char *expected)
{
   const time_t date = static_cast<time_t>(value);
   if(static_cast<long long>(date) != value)
      return;   // a shorter time_t cannot hold it
   xstring sent;
   ftp_upload_dated(date, sent);
   CHECK(sent.eq(expected));
   if(!sent.eq(expected))
      fprintf(stderr, "  %s: the server got \"%s\"\n", case_name, sent.get());
}

static void ftp_utime_normal() { check_utime(NORMAL_DATE, "MFMT 20200102030405 f\n"); }
static void ftp_utime_huge() { check_utime(1LL << 62, ""); }
static void ftp_utime_year_10000() { check_utime(YEAR_10000, ""); }
static void ftp_utime_negative() { check_utime(-(1LL << 62), ""); }

// The date of a copy, as FileCopy passes it on: none when there is none.
static void ftp_copy_month_99()
{
   const time_t date = ftp_date_of("month-99").ts;
   check_utime(date, "");
}

// "ls" of a listing with dates which are none.
static void ftp_ls_dates()
{
   xstring listing, out;
   listing.set("+r,s5,m4611686018427387904,\thuge\n"
               "+r,s5,m253402300800,\tlater\n"
               "+r,s5,m-4611686018427387904,\tearlier\n"
               "+r,s5,m1577934245,\tnormal\n"
               "type=file;size=5;modify=20209901000000; month99\n");
   dir_list(listing, false, out);
   static const char *const none[] = { "-  huge\r\n", "-  later\r\n", "-  earlier\r\n", "-  month99\r\n" };
   for(size_t i = 0; i < sizeof(none) / sizeof(*none); i++)
      CHECK(strstr(out, none[i]) != 0);
   CHECK(strstr(out, "2020-01-02") != 0);
   if(failures)
      fprintf(stderr, "%s", out.get());
}

// A negative size is no size.
static void ftp_ls_negative_sizes()
{
   xstring listing, out;
   listing.set("+r,s-5,\teplf\ntype=file;size=-5; mlsd\n");
   dir_list(listing, false, out);
   CHECK(strstr(out, "eplf") != 0 && strstr(out, "mlsd") != 0);
   CHECK(!strstr(out, "-5 "));
}

static void ftp_list_negative_size()
{
   SMTaskRef<FileAccess> fa(ftp_session("negative-sizes"));
   Result r;
   Ref<FileSet> set(list(fa.get_non_const(), r));
   CHECK(r.code == 0 && set);
   if(!set)
      return;
   const FileInfo *fi = set->FindByName("neg");
   CHECK(fi && !(fi->defined & fi->SIZE));
   fi = set->FindByName("pos");
   CHECK(fi && (fi->defined & fi->SIZE) && fi->size == 7);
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
   const double deadline = now() + 20;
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

// lftp uses IPv6 only where there is a global IPv6 address: a test on the
// loopback alone cannot connect over it, and checks the rule for the address
// which the server names instead.
static bool have_global_ipv6()
{
   struct ifaddrs *list = 0;
   if(getifaddrs(&list) != 0)
      return false;
   bool have = false;
   for(struct ifaddrs *i = list; i; i = i->ifa_next) {
      if(!i->ifa_addr || i->ifa_addr->sa_family != AF_INET6)
         continue;
      const struct in6_addr *a = &reinterpret_cast<struct sockaddr_in6 *>(i->ifa_addr)->sin6_addr;
      have = have || (!IN6_IS_ADDR_UNSPECIFIED(a) && !IN6_IS_ADDR_LOOPBACK(a) && !IN6_IS_ADDR_LINKLOCAL(a)
                      && !IN6_IS_ADDR_SITELOCAL(a) && !IN6_IS_ADDR_MULTICAST(a));
   }
   freeifaddrs(list);
   return have;
}

// A download over an IPv6 control connection to `peer`, where the server
// listens on ::1 (v6) or on 127.0.0.1. `named` is the address which the server
// gives for the data connection, and `replaced` whether the peer's is used
// instead of it.
static void ftp_download_v6(const char *mode, const char *peer, bool v6, const char *named, bool replaced)
{
   if(!have_global_ipv6()) {
#ifndef WITH_MODULES
      CHECK(address(named).is_bad_data_address(address(peer), true) == replaced);
#else
      (void)named;
      (void)replaced;
#endif
      return;
   }
   listen_v6 = v6;
   if(strstr(mode, "epsv") || strstr(mode, "cepr"))
      ResMgr::Set("ftp:prefer-epsv", 0, "yes");
   const int port = start_server("ftp", mode);
   char text[16];
   snprintf(text, sizeof(text), "%d", port);
   SMTaskRef<FileAccess> fa(FileAccess::New("ftp", peer, text));
   fa->Login("u", "x");
   Result r;
   retrieve(fa.get_non_const(), r);
   CHECK(r.code == 0 && r.data.eq(FTP_FILE));
   if(failures)
      fprintf(stderr, "  %s: code %d, error \"%.200s\"\n", case_name, r.code, r.err.get());
}

static void ftp_v6_epsv() { ftp_download_v6("v6-epsv-ok", "::1", true, "::1", false); }
static void ftp_v6_cepr() { ftp_download_v6("v6-cepr", "::1", true, "::1", false); }
static void ftp_v6_cepr_unique_local() { ftp_download_v6("v6-cepr-unique-local", "::1", true, "fd00::1", true); }
static void ftp_v6_cepr_mapped() { ftp_download_v6("v6-cepr-mapped", "::1", true, "::ffff:127.0.0.1", true); }
// The peer is a V4-mapped address, and the server is on IPv4. An address from
// PASV is V4-mapped then as well, which counts as reserved.
static void ftp_mapped_pasv() { ftp_download_v6("mapped", "::ffff:127.0.0.1", false, "::ffff:127.0.0.1", true); }
static void ftp_mapped_pasv_private()
{
   ftp_download_v6("mapped-pasv-private", "::ffff:127.0.0.1", false, "::ffff:10.1.2.3", true);
}
static void ftp_mapped_cepr()
{
   ftp_download_v6("mapped-cepr", "::ffff:127.0.0.1", false, "::ffff:127.0.0.1", true);
}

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

// A very long list of protection qualities.
static void http_auth_long_qop()
{
   limit_stack();
   Result r;
   http_get("long-qop", r);
   CHECK(r.code == 0 && r.data.begins_with("Digest ") && strstr(r.data, "qop=auth") != 0);
}

static void http_auth_many_params()
{
   Result r;
   http_get("many-params", r);
   CHECK(r.code == 0);
   CHECK(r.data.begins_with("Digest username=\"u\"") && strstr(r.data, "uri=\"/f\""));
   if(failures)
      fprintf(stderr, "  %s: code %d, error \"%.200s\", \"%.200s\"\n", case_name, r.code, r.err.get(),
              r.data.get());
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

// ---------------------------------------------------------------------------
// HTTP replies: chunk sizes, header lines, lengths and ranges, listings
// ---------------------------------------------------------------------------

static const char CHUNKS[] = "chunked format violated";
static const char HEADER_TOO_LONG[] = "reply header of the server is too long";
static const size_t MANY = 200000;   // more than a line of a header may have

// The gzip form of `head` followed by `zs` times 258 bytes "z": one block with
// the fixed Huffman codes of RFC 1951.
class Gzip {
   xstring out;
   unsigned acc;
   int held;

   void bits(unsigned v, int n)
   {
      for(int i = 0; i < n; i++) {
         acc |= ((v >> i) & 1u) << held;
         if(++held == 8) {
            out.append(static_cast<char>(acc));
            acc = 0;
            held = 0;
         }
      }
   }
   void code(unsigned v, int n)   // a Huffman code: the highest bit first
   {
      while(n-- > 0)
         bits((v >> n) & 1u, 1);
   }
   void literal(unsigned char c)
   {
      if(c < 144)
         code(0x30u + c, 8);
      else
         code(0x190u + c - 144u, 9);
   }
   static unsigned crc_of(unsigned crc, unsigned char c)
   {
      crc ^= c;
      for(int i = 0; i < 8; i++)
         crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
      return crc;
   }
   void le32(unsigned v)
   {
      for(int i = 0; i < 4; i++)
         out.append(static_cast<char>((v >> (8 * i)) & 0xFFu));
   }

public:
   Gzip(const char *head, size_t len, int zs = 0) : acc(0), held(0)
   {
      static const char start[10] = { '\x1f', '\x8b', 8, 0, 0, 0, 0, 0, 0, '\xff' };
      out.set("");
      out.append(start, sizeof(start));
      bits(1, 1);   // the last block
      bits(1, 2);   // fixed codes
      unsigned crc = 0xFFFFFFFFu;
      size_t total = len;
      for(size_t i = 0; i < len; i++) {
         literal(static_cast<unsigned char>(head[i]));
         crc = crc_of(crc, static_cast<unsigned char>(head[i]));
      }
      if(zs > 0) {
         literal('z');
         crc = crc_of(crc, 'z');
         total++;
         for(int i = 0; i < zs; i++) {
            code(0xC5u, 8);   // length 258
            code(0u, 5);      // distance 1
            for(int k = 0; k < 258; k++)
               crc = crc_of(crc, 'z');
            total += 258;
         }
      }
      code(0u, 7);   // end of the block
      if(held > 0)
         bits(0, 8 - held);
      le32(~crc);
      le32(static_cast<unsigned>(total));
   }
   const char *get() const { return out.get(); }
   size_t length() const { return out.length(); }
};

static const int BIG_ZS = 16000;   // 4 MB of "z" from 26 KB
static const size_t BIG_SIZE = 4 + 1 + BIG_ZS * 258u;

// The body which the split and the length cases send: some text which does not
// shrink much.
static void plain_text(xstring &text, size_t n)
{
   text.set("");
   for(size_t i = 0; i < n; i++)
      text.append(static_cast<char>('a' + (i * 7 + i / 26) % 26));
}

#define XML_HEAD "<?xml version=\"1.0\"?><multistatus xmlns=\"DAV:\">"
#define XML_TAIL "</multistatus>"
#define XML_OK "<status>HTTP/1.1 200 OK</status>"
#define XML_COLL "<propstat><prop><resourcetype><collection/></resourcetype></prop>" XML_OK "</propstat>"
#define XML_FILE(size) "<propstat><prop><resourcetype/><getcontentlength>" size "</getcontentlength></prop>" XML_OK "</propstat>"
#define XML_DIR_SELF "<response><href>/dir/</href>" XML_COLL "</response>"

// A response without a usable href, then a good one.
static const char DOC_NAMELESS[] = XML_HEAD "<response/><response><href>/dir/a</href>" XML_FILE("7") "</response>" XML_TAIL;
// A response inside a property which is outside of any response.
static const char DOC_WRAPPED[] = XML_HEAD "<creator-displayname><response><href>/dir/a</href></response></creator-displayname>" XML_TAIL;
// Properties after a response, outside of any response.
static const char DOC_AFTER[] = XML_HEAD "<response><href>/dir/f</href>" XML_FILE("5") "</response>"
   "<propstat><prop><getcontentlength>999</getcontentlength><resourcetype><collection/></resourcetype>"
   "</prop>" XML_OK "</propstat><creator-displayname>nobody</creator-displayname>"
   "<getlastmodified>Thu, 29 Jan 1998 22:12:57 GMT</getlastmodified>" XML_TAIL;
// A response inside another one.
static const char DOC_NESTED[] = XML_HEAD "<response><href>/dir/a</href>"
   "<response><href>/dir/b</href>" XML_COLL "</response>" XML_FILE("5") "</response>" XML_TAIL;

// Elements inside a name: only parts of it could be read.
static const char DOC_SPLIT_FIRST[] = XML_HEAD "<response><href><x>y</x>/dir/</href>" XML_COLL "</response>" XML_TAIL;
static const char DOC_SPLIT_MIDDLE[] =
   XML_HEAD "<response><href>/dir/sub<x/>/dir/</href>" XML_COLL "</response>" XML_TAIL;

static void listing_of(xstring &doc, int count)
{
   doc.set(XML_HEAD XML_DIR_SELF);
   for(int i = 0; i < count; i++)
      doc.appendf("<response><href>/dir/file-%05d</href>" XML_FILE("%d") "</response>", i, i);
   doc.append(XML_TAIL);
}

static int note_fd = -1;   // the server tells here which requests it got

static bool reply_head(int fd, const char *status, const char *fields, long long length)
{
   xstring head;
   head.setf("HTTP/1.1 %s\r\n%s", status, fields);
   if(length >= 0)
      head.appendf("Content-Length: %lld\r\n", length);
   head.append("\r\n");
   return write_all(fd, head.get(), head.length());
}

static bool reply_body(int fd, const char *status, const char *fields, const char *body, size_t len)
{
   return reply_head(fd, status, fields, static_cast<long long>(len)) && write_all(fd, body, len);
}

static bool reply_text(int fd, const char *status, const char *fields, const char *body)
{
   return reply_body(fd, status, fields, body, strlen(body));
}

static bool put_chunk(int fd, const char *data, size_t len, const char *size_format = "%zx\r\n")
{
   char size[64];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
   snprintf(size, sizeof(size), size_format, len);
#pragma GCC diagnostic pop
   return put(fd, size) && write_all(fd, data, len) && put(fd, "\r\n");
}

static void put_for_ever(int fd, const char *text)
{
   while(put(fd, text)) {
   }
}

static const char CHUNKED[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
static const char CHUNKED_GZIP[] =
   "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Encoding: gzip\r\n\r\n";

static bool part_reply(int fd, const char *mode, long long from, int connection, int request);

static xstring asked_line;   // the first line of the request which is answered

// The "pieces" modes: an answer holds at most a few bytes of the 20 of the file.
static bool pieces_reply(int fd, const char *mode, const xstring &sent, int connection, int request)
{
#define IS(m) (!strcmp(mode, "pieces" m))
   long long from = 0, to = 19;
   const char *range = strstr(sent, "Range: bytes=");
   if(range)
      sscanf(range, "Range: bytes=%lld-%lld", &from, &to);
   if(note_fd >= 0) {
      // which connection the request came on, and what it asked for
      xstring note;
      if(range)
         note.setf("%d %lld-%lld\n", connection, from, to);
      else
         note.setf("%d -\n", connection);
      write_all(note_fd, note, note.length());
   }
   if(to > 19)
      to = 19;
   const long long most = IS("-star") || IS("-then-whole") ? 3 : 5;
   long long last = from + most - 1 < to ? from + most - 1 : to;
   if(IS("-same")) {
      from = 10;
      last = 14;
   }
   // "-behind": every answer begins at 0, says that it goes to 14, and brings 5 bytes.
   // "-none", "-unsaid": it says that it goes to the end of the file instead;
   // "-none" says also that no ranges are taken.
   const bool whole = IS("-none") || IS("-unsaid");
   if(IS("-behind") || whole) {
      from = 0;
      last = 4;
   }
   // "-early": a part begins two bytes before what was asked for
   if(IS("-early") && from >= 2)
      from -= 2;
   if(IS("-then-whole") && request + connection > 2)
      return reply_text(fd, "200 OK", "", "abcdefghijklmnopqrst");
   const size_t len = IS("-empty") || IS("-empty-chunked") ? 0 : static_cast<size_t>(last - from + 1);
   const char *const data = "abcdefghijklmnopqrst" + from;
   // (only the first answer of "-star" tells the size)
   const bool size_told = !IS("-star") || from == 10;
   const bool close_it = IS("") || IS("-same") || IS("-behind") || whole || IS("-early") || IS("-empty")
      || IS("-star") || IS("-then-whole") || IS("-ended-by-close");
   xstring fields;
   fields.setf("%s%sContent-Range: bytes %lld-%lld/%s\r\n", close_it ? "Connection: close\r\n" : "",
               IS("-none") ? "Accept-Ranges: none\r\n" : "", from, IS("-behind") ? 14 : whole ? 19 : last,
               size_told ? "20" : "*");
   static const char PART[] = "206 Partial Content";
   if(IS("-chunked") || IS("-empty-chunked")) {
      fields.append("Transfer-Encoding: chunked\r\n");
      if(!reply_head(fd, PART, fields, -1) || (len > 0 && !put_chunk(fd, data, len)) || !put(fd, "0\r\n\r\n"))
         return false;
      return true;
   }
   if(IS("-ended-by-close")) {
      reply_head(fd, PART, fields, -1) && write_all(fd, data, len);
      return false;
   }
   return reply_body(fd, PART, fields, data, len) && !close_it;
#undef IS
}

// "parts-large": a file of many parts, one connection for all of them. It is
// asked for from PARTS_FROM: a part is no answer to a request without a Range.
static const int MANY_PARTS = 25;
static const long long PART_SIZE = 20000, PARTS_FROM = 100;
static const long long PARTS_SIZE = PARTS_FROM + MANY_PARTS * PART_SIZE;

static void large_file(xstring &out, long long from, long long len)
{
   fill(out, 'a', static_cast<size_t>(len));
   char *b = out.get_non_const();
   for(long long i = 0; i < len; i++)
      b[i] = static_cast<char>('a' + (from + i) % 23);
}

static bool large_reply(int fd, const xstring &sent)
{
   long long from = 0;
   const char *range = strstr(sent, "Range: bytes=");
   if(range)
      sscanf(range, "Range: bytes=%lld-", &from);
   xstring fields, part;
   large_file(part, from, PART_SIZE);
   fields.setf("Content-Range: bytes %lld-%lld/%lld\r\n", from, from + PART_SIZE - 1, PARTS_SIZE);
   return reply_body(fd, "206 Partial Content", fields, part, part.length());
}

// One reply. False: the connection is to be closed.
static bool http_reply(int fd, const char *mode, const xstring &method, const xstring &sent, long long from,
                       int connection, int request)
{
   const bool propfind = method.eq("PROPFIND");
   xstring text, big;

#define IS(m) (!strcmp(mode, m))
   // the answers to PROPFIND about "f" and about "g", some of them cut
   if(!strncmp(mode, "propfind-", 9)) {
      static int answers, about[2];
      const int g = strstr(asked_line, "/g ") != 0;
      answers++;
      const bool first = (++about[g] == 1);
      static const char DOC_F[] = XML_HEAD "<response><href>/f</href>" XML_FILE("7") "</response>" XML_TAIL;
      static const char DOC_G[] = XML_HEAD "<response><href>/g</href>" XML_FILE("9") "</response>" XML_TAIL;
      const char *const answer = g ? DOC_G : DOC_F;
      const size_t len = strlen(answer);
      static const char MULTI[] = "207 Multi-Status";
      if(IS("propfind-cut")) {
         if(first && !g) {
            reply_head(fd, MULTI, "Content-Type: text/xml\r\n", static_cast<long long>(len))
               && write_all(fd, answer, len / 2);
            return false;
         }
         return reply_body(fd, MULTI, "Content-Type: text/xml\r\n", answer, len);
      }
      // compressed, and only the end of the connection ends a body
      const Gzip z(answer, len);
      // at the same place for both files, or at another one each time
      const size_t cut = IS("propfind-gzip-cut-moving") ? 40 + static_cast<size_t>(answers)
                         : first                       ? 40
                                                        : z.length();
      reply_head(fd, MULTI, "Connection: close\r\nContent-Type: text/xml\r\nContent-Encoding: gzip\r\n", -1)
         && write_all(fd, z.get(), cut);
      return false;
   }
   if(!strncmp(mode, "pieces", 6))
      return pieces_reply(fd, mode, sent, connection, request);
   if(IS("parts-large"))
      return large_reply(fd, sent);
   // a question about "f" is refused, the one about "g" is answered
   if(IS("416-info")) {
      if(connection == 1)
         return reply_text(fd, "416 Requested Range Not Satisfiable", "", "");
      return reply_text(fd, "207 Multi-Status", "Content-Type: text/xml\r\n",
                        XML_HEAD "<response><href>/g</href>" XML_FILE("7") "</response>" XML_TAIL);
   }

   // a change which is answered as if it had a range
   if(IS("416-change") && !propfind)
      return reply_text(fd, "416 Requested Range Not Satisfiable", "Content-Range: bytes */0\r\n", "");
   // chunk sizes which are none
   const char *size_line = IS("chunk-negative") ? "FFFFFFFF00080000\r\n"
                           : IS("chunk-sign") ? "-5\r\n"
                           : IS("chunk-space") ? " 5\r\n"
                           : IS("chunk-0x") ? "0x5\r\n"
                           : IS("chunk-17-digits") ? "00000000000000005\r\n"
                           : IS("chunk-empty") ? "\r\n"
                           : IS("chunk-junk") ? "5g\r\n"
                           : IS("chunk-top-bit") ? "8000000000000000\r\n"
                                                 : 0;
   if(size_line) {
      put(fd, CHUNKED) && put(fd, size_line) && put(fd, "hello\r\n0\r\n\r\n");
      return false;
   }
   if(IS("chunk-negative-gzip")) {
      const Gzip z("PROBE\n", 6);
      put(fd, CHUNKED_GZIP) && put(fd, "FFFFFFFF00080000\r\n") && write_all(fd, z.get(), z.length())
         && put(fd, "\r\n0\r\n\r\n");
      return false;
   }
   if(IS("chunk-negative-gzip-short")) {
      const Gzip z("PROBE\n", 6);
      put(fd, CHUNKED_GZIP) && put(fd, "FFFFFFFF00001000\r\n") && write_all(fd, z.get(), z.length())
         && put(fd, "\r\n0\r\n\r\n");
      return false;
   }
   if(IS("chunk-line-endless")) {
      put(fd, CHUNKED) && put_long(fd, "", '0', MANY, "");
      pause();
   }

   // headers without an end
   if(IS("header-line-endless")) {
      put_long(fd, "HTTP/1.1 200 OK\r\nX-Mock: ", 'x', MANY, "");
      pause();
   }
   if(IS("header-line-long")) {
      put_long(fd, "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nX-Mock: ", 'x', 70000, "\r\n\r\ny");
      return false;
   }
   if(IS("header-line-12m")) {
      put_long(fd, "HTTP/1.1 200 OK\r\nX-Mock: ", 'x', 12u << 20, "");
      pause();
   }
   if(IS("header-endless")) {
      put(fd, "HTTP/1.1 200 OK\r\n") && put(fd, "");
      put_for_ever(fd, "X-Mock: and another one, and another one, and another one\r\n");
      return false;
   }
   if(IS("tunnel-endless")) {
      put(fd, "HTTP/1.1 200 Connection established\r\n");
      put_for_ever(fd, "X-Mock: and another one, and another one, and another one\r\n");
      return false;
   }
   if(IS("continue-endless")) {
      // long lines: the client takes one at a time
      put_for_ever(fd, "HTTP/1.1 100 Continue\r\n"
                       "X-Mock: and another one, and another one, and another one, and another one, and another one,"
                       " and another one, and another one, and another one, and another one, and another one\r\n\r\n");
      return false;
   }
   if(IS("trailer-endless")) {
      put(fd, CHUNKED) && put_chunk(fd, "hello", 5) && put(fd, "0\r\n");
      put_for_ever(fd, "X-Mock: and another one, and another one, and another one\r\n");
      return false;
   }
   if(IS("location-long-scheme")) {
      put_long(fd, "HTTP/1.1 302 Found\r\nContent-Length: 0\r\nLocation: ", 'h', 9u << 20, "://h/~x\r\n\r\n");
      return false;
   }

   // lengths and ranges which cannot be used
   if(IS("length-negative") || IS("length-overflow")) {
      xstring head;
      head.setf("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: %s\r\n\r\nx",
                IS("length-negative") ? "-5000000000" : "99999999999999999999");
      put(fd, head);
      return false;
   }
   if(IS("length-32bit")) {
      // 20 - 2^32, what a server with 32 bit numbers makes of a large length
      put(fd, "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: -4294967276\r\n\r\n01234567890123456789");
      return false;
   }
   const char *range = IS("range-ahead") ? "bytes 15-19/20"
                       : IS("range-reversed") ? "bytes 10-5/20"
                       : IS("range-negative") ? "bytes -5-19/20"
                       : IS("range-overflow") ? "bytes 10-99999999999999999999/100000000000000000000"
                       : IS("range-size-negative") ? "bytes 10-19/-5"
                                                   : 0;
   if(range) {
      xstring head;
      head.setf("HTTP/1.1 206 Partial Content\r\nConnection: close\r\nContent-Range: %s\r\n\r\nfghij", range);
      put(fd, head);
      return false;
   }
   if(IS("range-resume") || IS("range-behind")) {
      static const char file[] = "abcdefghijklmnopqrst";
      const long long first = IS("range-behind") ? 0 : from < 0 ? 0 : from;
      xstring field;
      field.setf("Content-Range: bytes %lld-19/20\r\n", first);
      return reply_text(fd, "206 Partial Content", field, file + first);
   }

   // challenges with something missing
   const char *challenge = IS("challenge-empty") ? "WWW-Authenticate: \r\n"
                           : IS("challenge-scheme-only") ? "WWW-Authenticate: Digest\r\n"
                           : IS("challenge-no-params") ? "WWW-Authenticate: Digest \r\nWWW-Authenticate: Basic \r\n"
                           : IS("challenge-empty-values") ? "WWW-Authenticate: Digest realm=, nonce=, qop=\r\n"
                                                        : 0;
   if(challenge)
      return reply_text(fd, "401 Unauthorized", challenge, "");

   if(IS("challenge-qop-unusable"))
      return reply_text(fd, "401 Unauthorized",
                        "WWW-Authenticate: Digest realm=\"r\", nonce=\"n\", qop=\"auth-int\"\r\n", "");
   if(IS("challenge-qop-list")) {
      if(strstr(sent, "Authorization: Digest ") && strstr(sent, "qop=auth,"))
         return reply_text(fd, "200 OK", "", "in");
      return reply_text(fd, "401 Unauthorized",
                        "WWW-Authenticate: Digest realm=\"r\", nonce=\"n\", qop=\"auth-int, auth\"\r\n", "");
   }

   // PROPFIND documents
   const char *doc = IS("rmdir-nameless") || IS("list-nameless") ? DOC_NAMELESS
                     : IS("rmdir-wrapped") || IS("list-wrapped") ? DOC_WRAPPED
                     : IS("rmdir-after") || IS("list-after") ? DOC_AFTER
                     : IS("rmdir-nested") || IS("list-nested") ? DOC_NESTED
                     : IS("rmdir-empty") || IS("416-change") ? XML_HEAD XML_DIR_SELF XML_TAIL
                     : IS("rmdir-split-first") || IS("list-split-first") ? DOC_SPLIT_FIRST
                     : IS("rmdir-split-middle") || IS("list-split-middle") ? DOC_SPLIT_MIDDLE
                     : IS("list-only-nameless") ? XML_HEAD XML_DIR_SELF "<response/>" XML_TAIL
                     : IS("list-no-path")
                        ? XML_HEAD "<response><href>ftp://h</href></response>"
                                   "<response><href>/dir/a</href>" XML_FILE("7") "</response>" XML_TAIL
                                         : 0;
   if(doc) {
      if(propfind)
         return reply_text(fd, "207 Multi-Status", "Content-Type: text/xml\r\n", doc);
      return reply_head(fd, "204 No Content", "", -1);
   }
   if(IS("list-5000")) {
      listing_of(text, 5000);
      return reply_body(fd, "207 Multi-Status", "Content-Type: text/xml\r\n", text, text.length());
   }

   // HTML listings
   if(IS("html-anchor-at-end")) {
      // "</a>" ends at byte 1000, which is where the parser takes its first
      // slice to, and a space follows.
      text.set("<a href=\"x\">");
      fill(big, 'i', 1000 - 4 - text.length());
      text.append(big).append("</a> \n<a href=\"y\">y</a>\n");
      return reply_body(fd, "200 OK", "Content-Type: text/html\r\n", text, text.length());
   }
   if(IS("html-odd-links")) {
      static const char page[] =
         "<html><a href=\"\">empty</a>\n<a href=''></a>\n<a href=\"&amp;\">a</a>\n"
         "<a href=\"f\">f</a> -rw-r--r--   1 u g 5 Jan  1\n"
         "<a href=\"l\">l -> t</a>lrwxrwxrwx 1 u g 1 Jan  1  2020\n</html>\n";
      return reply_text(fd, "200 OK", "Content-Type: text/html\r\n", page);
   }

   // what a valid server may send
   if(IS("chunked")) {
      put(fd, CHUNKED) && put_chunk(fd, "hello ", 6) && put_chunk(fd, "from the ", 9) && put_chunk(fd, "mock\n", 5)
         && put(fd, "0\r\n\r\n");
      return false;
   }
   if(IS("chunk-digits")) {
      fill(big, 'd', 0xABCDE);
      put(fd, CHUNKED) && put_chunk(fd, big, big.length(), "%zX\r\n")
         && put_chunk(fd, big, big.length(), "%016zx\r\n") && put(fd, "0\r\n\r\n");
      return false;
   }
   if(IS("chunk-padded")) {
      put(fd, CHUNKED) && put_chunk(fd, "hello ", 6, "%zx   \r\n") && put_chunk(fd, "from the ", 9, "%zx\t\r\n")
         && put_chunk(fd, "mock\n", 5, "%zx\n") && put(fd, "0  \r\n\r\n");
      return false;
   }
   if(IS("chunk-extension")) {
      put(fd, CHUNKED) && put_chunk(fd, "hello ", 6, "%zx;name=value\r\n")
         && put_chunk(fd, "from the ", 9, "%zx ; q=\"a;b\"\r\n") && put_chunk(fd, "mock\n", 5, "%zx;\r\n")
         && put(fd, "0;last\r\n\r\n");
      return false;
   }
   if(IS("chunk-trailer")) {
      put(fd, CHUNKED) && put_chunk(fd, "hello from the mock\n", 20)
         && put(fd, "0\r\nX-Trailer: one\r\nX-Other: two\r\n\r\n");
      return false;
   }
   if(IS("keep-alive")) {
      text.setf("connection %d request %d", connection, request);
      return put(fd, CHUNKED) && put_chunk(fd, text, text.length()) && put(fd, "0\r\n\r\n");
   }
   if(IS("chunked-gzip") || IS("chunked-gzip-large")) {
      const Gzip z("head", 4, IS("chunked-gzip") ? 10 : BIG_ZS);
      put(fd, CHUNKED_GZIP) && put_chunk(fd, z.get(), z.length()) && put(fd, "0\r\n\r\n");
      return false;
   }
   if(IS("gzip-length") || IS("gzip-length-large")) {
      const Gzip z("head", 4, IS("gzip-length") ? 10 : BIG_ZS);
      return reply_body(fd, "200 OK", "Content-Encoding: gzip\r\n", z.get(), z.length());
   }
   if(IS("gzip-close-large")) {
      const Gzip z("head", 4, BIG_ZS);
      reply_head(fd, "200 OK", "Connection: close\r\nContent-Encoding: gzip\r\n", -1)
         && write_all(fd, z.get(), z.length());
      return false;
   }
   if(IS("gzip-split")) {
      plain_text(text, 3000);
      const Gzip z(text, text.length());
      const size_t half = z.length() / 2;
      xstring size;
      size.setf("%zx\r\n", z.length());
      put(fd, CHUNKED_GZIP) && put(fd, size) && write_all(fd, z.get(), half);
      usleep(100000);
      write_all(fd, z.get() + half, z.length() - half) && put(fd, "\r\n0\r\n\r\n");
      return false;
   }
   if(IS("long-headers")) {
      if(request > 1) {
         // the cookie comes back
         text.set(strstr(sent, "Cookie: c=vvv") ? "cookie" : "no cookie");
         return reply_body(fd, "200 OK", "", text, text.length());
      }
      xstring fields, value;
      fill(value, 'v', 32 << 10);
      fields.vset("Set-Cookie: c=", value.get(), "; path=/; domain=127.0.0.1\r\n", (const char *)0);
      for(int i = 0; i < 200; i++)
         fields.appendf("X-Mock-%d: some value\r\n", i);
      return reply_text(fd, "200 OK", fields, "first");
   }
   if(IS("post-redirect"))
      return reply_text(fd, "302 Found", "Location: other\r\n", "");
   if(IS("error-text"))
      return reply_text(fd, "403 Forbidden", "Content-Type: text/html\r\n", "<p>not for you</p>\nnor for me\n");
#undef IS
   return part_reply(fd, mode, from, connection, request);
}

// Parts, compressed bodies and header fields.

// "head", the byte "z" and then 258 of it `Z_RUNS` times: 51605 bytes which
// are a few hundred when compressed.
static const int Z_RUNS = 200;
static const size_t Z_SIZE = 4 + 1 + Z_RUNS * 258u;
static const char GZIP_FIELD[] = "Content-Encoding: gzip\r\n";

static bool gzip_reply(int fd, const char *mode, long long from, int connection)
{
#define IS(m) (!strcmp(mode, m))
   const Gzip z("head", 4, Z_RUNS);
   const size_t size = z.length();
   const size_t half = size / 2;
   const bool first = (connection == 1);
   xstring field, body;

   // the connection is lost in the middle of the first reply
   if(!strncmp(mode, "gzip-lost", 9) && first) {
      reply_head(fd, "200 OK", GZIP_FIELD, static_cast<long long>(size)) && write_all(fd, z.get(), half);
      return false;
   }
   if(IS("gzip-lost-refused") || ((IS("gzip-lost-416") || IS("gzip-resume-416")) && from >= 0)) {
      field.setf("Content-Range: bytes */%d\r\n", static_cast<int>(size));
      return reply_text(fd, "416 Requested Range Not Satisfiable", field, "");
   }
   if(IS("gzip-range-part") && from >= 0 && from < static_cast<long long>(size)) {
      field.setf("Content-Encoding: gzip\r\nContent-Range: bytes %lld-%d/%d\r\n", from,
                 static_cast<int>(size) - 1, static_cast<int>(size));
      return reply_body(fd, "206 Partial Content", field, z.get() + from, size - static_cast<size_t>(from));
   }

   // the body ends before the compressed stream does
   if(IS("gzip-short-close") || (IS("gzip-short-close-once") && first)) {
      reply_head(fd, "200 OK", "Connection: close\r\nContent-Encoding: gzip\r\n", -1) && write_all(fd, z.get(), half);
      return false;
   }
   if(IS("gzip-short-close-once")) {
      reply_head(fd, "200 OK", "Connection: close\r\nContent-Encoding: gzip\r\n", -1) && write_all(fd, z.get(), size);
      return false;
   }
   // cut at another place each time
   if(IS("gzip-short-moving")) {
      reply_head(fd, "200 OK", "Connection: close\r\nContent-Encoding: gzip\r\n", -1)
         && write_all(fd, z.get(), half + static_cast<size_t>(connection));
      return false;
   }
   // two answers with no byte of a body
   if(IS("gzip-nothing-twice")) {
      reply_head(fd, "200 OK", "Connection: close\r\nContent-Encoding: gzip\r\n", -1)
         && (connection > 2 ? write_all(fd, z.get(), size) : true);
      return false;
   }
   if(IS("gzip-short-chunked")) {
      put(fd, CHUNKED_GZIP) && put_chunk(fd, z.get(), half) && put(fd, "0\r\n\r\n");
      return false;
   }
   if(IS("gzip-short-length"))
      return reply_body(fd, "200 OK", GZIP_FIELD, z.get(), half);
   if(IS("gzip-short-trailer"))
      return reply_body(fd, "200 OK", GZIP_FIELD, z.get(), size - 8);
   if(IS("gzip-nothing-close")) {
      reply_head(fd, "200 OK", "Connection: close\r\nContent-Encoding: gzip\r\n", -1);
      return false;
   }
   if(IS("gzip-nothing-length"))
      return reply_body(fd, "200 OK", GZIP_FIELD, "", 0);
   if(IS("gzip-nothing-chunked")) {
      put(fd, CHUNKED_GZIP) && put(fd, "0\r\n\r\n");
      return false;
   }

   body.nset(z.get(), static_cast<int>(size));
   if(IS("gzip-bad-end"))
      body.get_non_const()[size - 8] ^= 1;   // the checksum
   if(IS("gzip-members")) {
      const Gzip second("tail", 4);
      body.append(second.get(), second.length());
   }
   if(IS("gzip-zeros"))
      for(int i = 0; i < 100; i++)
         body.append('\0');
   return reply_body(fd, "200 OK", GZIP_FIELD, body, body.length());
#undef IS
}

static const char LETTERS[] = "abcdefghijklmnopqrst";

static bool part_reply(int fd, const char *mode, long long from, int connection, int request)
{
#define IS(m) (!strcmp(mode, m))
   static const char PART[] = "206 Partial Content";
   const char *tail = LETTERS + 10;
   xstring text, big;
   if(!strncmp(mode, "gzip-", 5))
      return gzip_reply(fd, mode, from, connection);

   if(IS("range-unknown-size")) {
      text.setf("Content-Range: bytes %lld-19/*\r\n", from < 0 ? 0 : from);
      return reply_text(fd, PART, text, LETTERS + (from < 0 ? 0 : from));
   }
   if(IS("range-missing"))
      return reply_text(fd, PART, "", tail);
   if(IS("range-multipart"))
      return reply_text(fd, PART,
                        "Content-Type: multipart/byteranges; boundary=x\r\nContent-Range: bytes 10-19/20\r\n", tail);
   if(IS("range-first-five"))
      return reply_text(fd, PART, "Content-Range: bytes 0-4/20\r\n", "abcde");
   // a size in another unit; the body comes in two parts
   if(IS("range-items")) {
      if(reply_head(fd, "200 OK", "Content-Range: items 0-4/5\r\n", 20) && write_all(fd, LETTERS, 10)) {
         usleep(300000);
         return write_all(fd, LETTERS + 10, 10);
      }
      return false;
   }
   if(IS("range-other-unit"))
      return reply_text(fd, PART, "Content-Range: items 10-19/20\r\n", tail);
   if(IS("range-last-unset")) {
      // no other length is told
      reply_head(fd, PART, "Connection: close\r\nContent-Range: bytes 10--1/20\r\n", -1) && put(fd, tail);
      return false;
   }
   if(IS("range-limit"))
      return reply_text(fd, PART, "Content-Range: bytes 10-14/20\r\n", "klmno");
   if(IS("range-nothing"))
      return reply_text(fd, PART, "Content-Range: bytes 20-19/20\r\n", "");
   if(IS("range-nothing-chunked")) {
      put(fd, "HTTP/1.1 206 Partial Content\r\nTransfer-Encoding: chunked\r\n"
              "Content-Range: bytes 20-19/20\r\n\r\n0\r\n\r\n");
      return false;
   }
   // the last byte is given too high
   if(IS("range-end-beyond") || IS("range-end-beyond-length")) {
      fill(big, 'b', 1000);
      const bool length = IS("range-end-beyond-length");
      // in two pieces, the first one longer than the size which is told
      if(reply_head(fd, PART, "Connection: close\r\nContent-Range: bytes 0-999/500\r\n", length ? 1000 : -1)
         && write_all(fd, big, 600)) {
         usleep(100000);
         write_all(fd, big.get() + 600, big.length() - 600);
      }
      return false;
   }
   if(IS("range-end-one-high")) {
      reply_head(fd, PART, "Connection: close\r\nContent-Range: bytes 10-20/20\r\n", -1) && put(fd, tail);
      return false;
   }

   // a range which cannot be satisfied
   if(IS("416-complete"))
      return reply_text(fd, "416 Requested Range Not Satisfiable", "Content-Range: bytes */20\r\n", "");
   if(IS("416-silent") && from < 0)
      return reply_text(fd, "200 OK", "", LETTERS);
   if(IS("416-silent") || IS("416-unasked"))
      return reply_text(fd, "416 Requested Range Not Satisfiable", "", "");

   // header fields
   if(IS("encoding-continue"))
      return put(fd, "HTTP/1.1 100 Continue\r\nContent-Encoding: gzip\r\n\r\n")
             && reply_text(fd, "200 OK", "", "hello");
   if(IS("length-differ")) {
      put(fd, "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 3\r\n\r\nhello");
      return false;
   }
   if(IS("length-continue-close")) {
      put(fd, "HTTP/1.1 100 Continue\r\nContent-Length: 0\r\n\r\n"
              "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nhello");
      return false;
   }
   if(IS("length-twice"))
      return put(fd, "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\nhello");
   if(IS("length-continue"))
      return put(fd, "HTTP/1.1 100 Continue\r\nContent-Length: 0\r\n\r\n")
             && reply_text(fd, "200 OK", "", "hello");
   if(IS("blank-after-chunked")) {
      put(fd, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked \t\r\n\r\n") && put_chunk(fd, "hello", 5)
         && put(fd, "0\r\n\r\n");
      return false;
   }
   if(IS("tab-before-chunked")) {
      put(fd, "HTTP/1.1 200 OK\r\nTransfer-Encoding:\tchunked\r\n\r\n") && put_chunk(fd, "hello", 5)
         && put(fd, "0\r\n\r\n");
      return false;
   }
   if(IS("header-line-64k") || IS("header-line-over-64k")) {
      // "X-Mock: " and the rest make a line of 65536 bytes, or of one more
      put_long(fd, "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Mock: ", 'x',
               65536 - 8 + (IS("header-line-over-64k") ? 1 : 0), "\r\n\r\nhello");
      return false;
   }
   if(IS("trailer-long")) {
      text.setf("connection %d request %d", connection, request);
      if(!put(fd, CHUNKED) || !put_chunk(fd, text, text.length()) || !put(fd, "0\r\n"))
         return false;
      fill(big, 't', 1000);
      for(int i = 0; i < 200; i++)
         if(!put(fd, "X-Mock: ") || !put(fd, big) || !put(fd, "\r\n"))
            return false;
      return put(fd, "\r\n");
   }
#undef IS
   return false;
}

static void serve_reply(int fd, const char *mode)
{
   static int connections;
   connections++;
   xstring line, method, sent;
   for(int request = 1;; request++) {
      if(!net_line(fd, line))
         return;
      asked_line.set(line);
      const char *space = strchr(line, ' ');
      method.nset(line, space ? static_cast<int>(space - line.get()) : static_cast<int>(line.length()));
      long long body = 0, from = -1;
      sent.set("");
      // net_line() keeps only the start of a long line
      do {
         if(!net_line(fd, line))
            return;
         sent.append(line).append('\n');
         if(!strncasecmp(line, "Content-Length: ", 16))
            body = atoll(line.get() + 16);
         if(!strncasecmp(line, "Range: bytes=", 13))
            from = atoll(line.get() + 13);
      } while(line.length() > 0);
      char c;
      while(body-- > 0)
         if(!read_all(fd, &c, 1))
            return;
      if(note_fd >= 0) {
         xstring note;
         note.vset(method.get(), "\n", (const char *)0);
         write_all(note_fd, note, note.length());
      }
      // the answer to CONNECT needs no method of its own
      if(!http_reply(fd, mode, method, sent, from, connections, request))
         return;
   }
}

// The client side.

static void *volatile kept_block;   // keeps the freed memory below it from being given back

// A reply holds what the server sent and nothing else. This readies memory
// with bytes the server did not send, so that the check can tell them apart.
static void prepare_unsent_bytes()
{
   static void *blocks[400];
   const int n = sizeof(blocks) / sizeof(*blocks);
   for(int i = 0; i < n; i++) {
      const size_t size = 2048 + (i % 30) * 4096;
      char *p = static_cast<char *>(malloc(size));
      for(size_t j = 0; j + 8 <= size; j += 8)
         memcpy(p + j, "NOT-SENT", 8);
      blocks[i] = p;
   }
   kept_block = malloc(64);
   for(int i = 0; i < n; i++)
      free(blocks[i]);
}

struct HttpServer {
   int port;
   int notes;   // the methods of the requests, a line each
};

static HttpServer reply_server(const char *mode)
{
   int fds[2];
   if(pipe(fds) != 0) {
      perror("pipe");
      _exit(3);
   }
   fcntl(fds[0], F_SETFL, O_NONBLOCK);
   note_fd = fds[1];
   const HttpServer server = { start_server("reply", mode), fds[0] };
   close(fds[1]);
   note_fd = -1;
   return server;
}

static void requests_of(const HttpServer &server, xstring &notes)
{
   char buf[1024];
   notes.set("");
   ssize_t n;
   while((n = read(server.notes, buf, sizeof(buf))) > 0)
      notes.append(buf, static_cast<size_t>(n));
}

static void read_from(FileAccess *fa, const char *file, off_t pos, Result &r, double seconds = 8)
{
   r.code = TIMED_OUT;
   r.err.set("");
   r.data.set("");
   fa->Open(file, FA::RETRIEVE, pos);
   Buffer buf;
   const double deadline = now() + seconds;
   while(now() < deadline) {
      step();
      const int res = fa->Read(&buf, 0x10000);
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

static int count_of(const xstring &log, const char *what)
{
   int n = 0;
   for(const char *p = log.get(); p && (p = strstr(p, what)) != 0; p += strlen(what))
      n++;
   return n;
}

static void http_fetch(const char *mode, Result &r, off_t pos = 0, double seconds = 8)
{
   const HttpServer server = reply_server(mode);
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   read_from(fa.get_non_const(), "f", pos, r, seconds);
   fa->Close();
}

static void tell(const Result &r)
{
   fprintf(stderr, "  %s: code %d, error \"%.200s\", %d bytes of data, \"%.60s\"\n", case_name, r.code,
           r.err.get(), static_cast<int>(r.data.length()), r.data.get());
}

static void http_refused(const char *mode, const char *what, off_t pos = 0)
{
   Result r;
   http_fetch(mode, r, pos);
   check_refused(r, what);
   CHECK(r.data.length() == 0);
   if(failures)
      tell(r);
}

static void http_gives(const char *mode, const char *data, off_t pos = 0)
{
   Result r;
   http_fetch(mode, r, pos);
   CHECK(r.code == 0);
   CHECK(r.data.eq(data));
   if(failures)
      tell(r);
}

static void http_chunk_negative() { http_refused("chunk-negative", CHUNKS); }
static void http_chunk_sign() { http_refused("chunk-sign", CHUNKS); }
static void http_chunk_space() { http_refused("chunk-space", CHUNKS); }
static void http_chunk_0x() { http_refused("chunk-0x", CHUNKS); }
static void http_chunk_17_digits() { http_refused("chunk-17-digits", CHUNKS); }
static void http_chunk_empty() { http_refused("chunk-empty", CHUNKS); }
static void http_chunk_junk() { http_refused("chunk-junk", CHUNKS); }
static void http_chunk_top_bit() { http_refused("chunk-top-bit", CHUNKS); }
static void http_chunk_line_endless() { http_refused("chunk-line-endless", CHUNKS); }

// No byte which the server did not send reaches the reader.
static void chunk_negative_gzip(const char *mode)
{
   const HttpServer server = reply_server(mode);
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   prepare_unsent_bytes();
   Result r;
   read_from(fa.get_non_const(), "f", 0, r);
   CHECK(r.data.length() == 0 || r.data.eq("PROBE\n"));
   if(failures) {
      int marks = 0;
      for(size_t i = 0; i + 8 <= r.data.length(); i++)
         marks += !memcmp(r.data.get() + i, "NOT-SENT", 8);
      fprintf(stderr, "  %d bytes for 6 sent, %d groups of bytes the server did not send\n",
              static_cast<int>(r.data.length()), marks);
      tell(r);
   }
   check_refused(r, CHUNKS);
}

static void http_chunk_negative_gzip() { chunk_negative_gzip("chunk-negative-gzip"); }
static void http_chunk_negative_gzip_short() { chunk_negative_gzip("chunk-negative-gzip-short"); }

static void http_header_line_endless() { http_refused("header-line-endless", LONG_LINE); }
static void http_header_line_long() { http_refused("header-line-long", LONG_LINE); }
static void http_header_endless() { http_refused("header-endless", HEADER_TOO_LONG); }
static void http_continue_endless() { http_refused("continue-endless", HEADER_TOO_LONG); }
static void http_location_long_scheme() { http_refused("location-long-scheme", LONG_LINE); }

static void http_trailer_endless()
{
   Result r;
   http_fetch("trailer-endless", r);
   check_refused(r, HEADER_TOO_LONG);
   CHECK(r.data.eq("hello"));
}

// A line of 12 MB without an end is given up early.
static void http_header_line_12m()
{
   const double start = now();
   Result r;
   http_fetch("header-line-12m", r, 0, 40);
   const double spent = now() - start;
   check_refused(r, LONG_LINE);
   CHECK(spent < 20);
   fprintf(stderr, "  %s: %.1f s\n", case_name, spent);
}

#if USE_SSL
// The reply to CONNECT goes through the same check.
static void http_tunnel_header_endless()
{
   const HttpServer server = reply_server("tunnel-endless");
   xstring proxy;
   proxy.setf("http://127.0.0.1:%d", server.port);
   ResMgr::Set("https:proxy", 0, proxy);
   SMTaskRef<FileAccess> fa(FileAccess::New("https", "example.invalid"));
   Result r;
   read_from(fa.get_non_const(), "f", 0, r);
   check_refused(r, HEADER_TOO_LONG);
}
#endif

static void http_length_negative() { http_refused("length-negative", BAD_FORMAT); }
static void http_length_overflow() { http_refused("length-overflow", BAD_FORMAT); }
static void http_range_ahead() { http_refused("range-ahead", "later part", 10); }
static void http_range_reversed() { http_refused("range-reversed", BAD_FORMAT, 10); }
static void http_range_negative() { http_refused("range-negative", BAD_FORMAT, 10); }
static void http_range_overflow() { http_refused("range-overflow", BAD_FORMAT, 10); }
static void http_range_size_negative() { http_refused("range-size-negative", BAD_FORMAT, 10); }

static void http_length_32bit() { http_gives("length-32bit", "01234567890123456789"); }
static void http_range_resume() { http_gives("range-resume", "klmnopqrst", 10); }
static void http_range_behind() { http_gives("range-behind", "klmnopqrst", 10); }

static void http_chunked() { http_gives("chunked", "hello from the mock\n"); }
static void http_chunk_padded() { http_gives("chunk-padded", "hello from the mock\n"); }
static void http_chunk_extension() { http_gives("chunk-extension", "hello from the mock\n"); }
static void http_chunk_trailer() { http_gives("chunk-trailer", "hello from the mock\n"); }

static void http_chunk_digits()
{
   Result r;
   http_fetch("chunk-digits", r);
   xstring all;
   fill(all, 'd', 2 * 0xABCDE);
   CHECK(r.code == 0 && r.data.eq(all));
}

static void http_keep_alive()
{
   const HttpServer server = reply_server("keep-alive");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   Result r;
   read_from(fa.get_non_const(), "f", 0, r);
   CHECK(r.code == 0 && r.data.eq("connection 1 request 1"));
   fa->Close();
   read_from(fa.get_non_const(), "g", 0, r);
   CHECK(r.code == 0 && r.data.eq("connection 1 request 2"));
   if(failures)
      tell(r);
}

// "head", then 258 times `zs` bytes and one more.
static void check_inflated(const char *mode, int zs)
{
   Result r;
   http_fetch(mode, r, 0, 30);
   const size_t size = 4 + 1 + zs * 258u;
   CHECK(r.code == 0);
   CHECK(r.data.length() == size);
   size_t wrong = 0;
   for(size_t i = 4; i < r.data.length(); i++)
      wrong += (r.data[i] != 'z');
   CHECK(wrong == 0 && r.data.begins_with("head"));
   if(failures)
      tell(r);
}

static void http_chunked_gzip() { check_inflated("chunked-gzip", 10); }
static void http_chunked_gzip_large() { check_inflated("chunked-gzip-large", BIG_ZS); }
static void http_gzip_length() { check_inflated("gzip-length", 10); }
static void http_gzip_length_large() { check_inflated("gzip-length-large", BIG_ZS); }
static void http_gzip_close_large() { check_inflated("gzip-close-large", BIG_ZS); }

static void http_gzip_split()
{
   xstring text;
   plain_text(text, 3000);
   Result r;
   http_fetch("gzip-split", r);
   CHECK(r.code == 0 && r.data.eq(text));
   if(failures)
      tell(r);
}

static void http_long_headers()
{
   ResMgr::Set("http:set-cookies", 0, "yes");
   const HttpServer server = reply_server("long-headers");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   Result r;
   read_from(fa.get_non_const(), "f", 0, r);
   CHECK(r.code == 0 && r.data.eq("first"));
   fa->Close();
   read_from(fa.get_non_const(), "f", 0, r);
   CHECK(r.code == 0 && r.data.eq("cookie"));
   if(failures)
      tell(r);
}

// The target of a redirected POST is made from the command and the Location.
static void http_post_redirect()
{
   const HttpServer server = reply_server("post-redirect");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   fa->Open("POST dir/form a=b", FA::QUOTE_CMD);
   Result r;
   const double deadline = now() + 8;
   Buffer buf;
   while(now() < deadline) {
      step();
      const int res = fa->Read(&buf, 0x10000);
      if(res == FA::DO_AGAIN)
         continue;
      r.code = res;
      break;
   }
   CHECK(r.code == FA::FILE_MOVED);
   const char *to = fa->GetNewLocation();
   xstring expected;
   expected.setf("http://u@127.0.0.1:%d/dir/other", server.port);
   CHECK(to && expected.eq(to));
   if(failures)
      fprintf(stderr, "  %s: code %d, to \"%.200s\"\n", case_name, r.code, to ? to : "(none)");
}

static void http_error_text()
{
   Result r;
   http_fetch("error-text", r);
   CHECK(r.code == FA::NO_ACCESS && strstr(r.err, "403") != 0);
}

// A challenge with something missing: the reply is reported as it is.
static void http_challenge(const char *mode)
{
   const HttpServer server = reply_server(mode);
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   Result r;
   read_from(fa.get_non_const(), "f", 0, r);
   CHECK(r.code != TIMED_OUT && r.code < 0);
   CHECK(strstr(r.err, "401") != 0);
   // and it is not asked again and again
   xstring notes;
   requests_of(server, notes);
   CHECK(notes.length() <= 2 * sizeof("GET"));
   if(failures)
      tell(r);
}

static void http_challenge_empty() { http_challenge("challenge-empty"); }
static void http_challenge_scheme_only() { http_challenge("challenge-scheme-only"); }
static void http_challenge_no_params() { http_challenge("challenge-no-params"); }
static void http_challenge_empty_values() { http_challenge("challenge-empty-values"); }
static void http_challenge_qop_unusable() { http_challenge("challenge-qop-unusable"); }
static void http_challenge_qop_list() { http_gives("challenge-qop-list", "in"); }

// Parts of a file.
static void http_range_unknown_size() { http_gives("range-unknown-size", "klmnopqrst", 10); }
static void http_range_missing() { http_refused("range-missing", "without saying which part", 10); }
static void http_range_multipart() { http_refused("range-multipart", "without saying which part", 10); }
static void http_range_unasked_part() { http_refused("range-first-five", "another part"); }
static void http_range_short() { http_refused("range-first-five", "another part", 10); }
static void http_range_items() { http_gives("range-items", LETTERS); }
static void http_range_other_unit() { http_refused("range-other-unit", "without saying which part", 10); }
static void http_range_last_unset() { http_gives("range-last-unset", "klmnopqrst", 10); }
static void http_range_nothing() { http_gives("range-nothing", "", 20); }
static void http_range_nothing_chunked() { http_gives("range-nothing-chunked", "", 20); }
static void http_range_end_one_high() { http_gives("range-end-one-high", "klmnopqrst", 10); }

static void range_end_beyond(const char *mode)
{
   Result r;
   http_fetch(mode, r);
   xstring all;
   fill(all, 'b', 1000);
   CHECK(r.code == 0 && r.data.eq(all));
   if(failures)
      tell(r);
}

static void http_range_end_beyond() { range_end_beyond("range-end-beyond"); }
static void http_range_end_beyond_length() { range_end_beyond("range-end-beyond-length"); }

// A part with an end, as "cat" with a limit and pget ask for it.
static void http_range_limit()
{
   const HttpServer server = reply_server("range-limit");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   fa->Open("f", FA::RETRIEVE, 10);
   fa->SetLimit(15);
   Result r;
   Buffer buf;
   const double deadline = now() + 8;
   while(now() < deadline) {
      step();
      const int res = fa->Read(&buf, 0x10000);
      if(res > 0) {
         buf.SpaceAdd(res);
         continue;
      }
      if(res == FA::DO_AGAIN)
         continue;
      r.code = res;
      break;
   }
   const char *b;
   int len;
   buf.Get(&b, &len);
   CHECK(r.code == 0 && len == 5 && !memcmp(b, "klmno", 5));
}

// A server which answers with a smaller part than asked for: the rest is asked
// for, from where the part has ended.

// Reads "f" from `pos` (up to `limit`, if not 0) from a "pieces" server; the
// size which is told goes to "size", and the requests to "requests".
static void read_pieces(const char *mode, off_t pos, off_t limit, Result &r, off_t &size, xstring &requests)
{
   const HttpServer server = reply_server(mode);
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   fa->Open("f", FA::RETRIEVE, pos);
   if(limit > 0)
      fa->SetLimit(limit);
   size = NO_SIZE;
   fa->WantSize(&size);
   Buffer buf;
   const double deadline = now() + 8;
   while(now() < deadline) {
      step();
      const int res = fa->Read(&buf, 0x10000);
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
   requests_of(server, requests);
   fa->Close();
}

static void http_pieces(const char *mode, off_t limit, const char *data, const char *asked)
{
   // a request for the rest does not wait
   ResMgr::Set("net:reconnect-interval-base", 0, "30");
   Result r;
   off_t size;
   xstring requests;
   read_pieces(mode, 10, limit, r, size, requests);
   CHECK(r.code == 0);
   CHECK(r.data.eq(data));
   CHECK(size == 20);
   CHECK(requests.eq(asked));
   if(failures) {
      tell(r);
      fprintf(stderr, "  size %lld, requests:\n%s", static_cast<long long>(size), requests.get());
   }
}

#define REST "klmnopqrst"
static void http_part_short()
{
   http_pieces("pieces", 0, REST, "GET\n1 10-19\nGET\n2 15-19\n");
}
static void http_part_short_keep_alive()
{
   http_pieces("pieces-keep", 0, REST, "GET\n1 10-19\nGET\n1 15-19\n");
}
static void http_part_short_chunked()
{
   http_pieces("pieces-chunked", 0, REST, "GET\n1 10-19\nGET\n1 15-19\n");
}
static void http_part_short_ended_by_close()
{
   http_pieces("pieces-ended-by-close", 0, REST, "GET\n1 10-19\nGET\n2 15-19\n");
}
// only the first part tells the size of the file
static void http_part_short_size_told_once()
{
   http_pieces("pieces-star", 0, REST, "GET\n1 10-19\nGET\n2 13-19\nGET\n3 16-19\nGET\n4 19-19\n");
}
// the Range of the second request is not taken
static void http_part_short_then_whole()
{
   ResMgr::Set("net:reconnect-interval-base", 0, "30");
   Result r;
   off_t size;
   xstring requests;
   read_pieces("pieces-then-whole", 10, 0, r, size, requests);
   CHECK(r.code == 0 && r.data.eq(REST) && size == 20);
   if(failures)
      tell(r);
}
// The limit is the end of what is asked for.
static void http_part_limit()
{
   http_pieces("pieces", 15, "klmno", "GET\n1 10-14\n");
}
static void http_part_short_of_limit()
{
   http_pieces("pieces", 18, "klmnopqr", "GET\n1 10-17\nGET\n2 15-17\n");
}

// A part which brings nothing new: the download ends with an error.
static void http_part_repeated()
{
   Result r;
   off_t size;
   xstring requests;
   read_pieces("pieces-same", 10, 0, r, size, requests);
   CHECK(r.code != TIMED_OUT && r.code < 0);
   CHECK(strstr(r.err, "another part"));
   CHECK(r.data.eq("klmno"));
   CHECK(requests.eq("GET\n1 10-19\nGET\n2 15-19\n"));
   if(failures) {
      tell(r);
      fprintf(stderr, "%s", requests.get());
   }
}

static void http_part_empty(const char *mode)
{
   ResMgr::Set("net:max-retries", 0, "3");
   ResMgr::Set("net:reconnect-interval-base", 0, "0");
   Result r;
   off_t size;
   xstring requests;
   read_pieces(mode, 10, 0, r, size, requests);
   CHECK(r.code != TIMED_OUT && r.code < 0);
   CHECK(strstr(r.err, "max-retries"));
   CHECK(r.data.length() == 0);
   CHECK(count_of(requests, "GET\n") == 3);
   if(failures) {
      tell(r);
      fprintf(stderr, "%s", requests.get());
   }
}
static void http_part_nothing_in_it() { http_part_empty("pieces-empty"); }
static void http_part_nothing_in_chunks() { http_part_empty("pieces-empty-chunked"); }

// The reader takes the file from its start where that is what comes, as a file
// copy does.
static void take_from_start(FileAccess *fa)
{
   if(fa->GetRealPos() == 0 && fa->GetPos() > 0)
      fa->SeekReal();
}

// A part begins before the position: a reader which takes it from its start gets
// some data with each try, but the position goes no further than 5. Those tries
// are counted, and the third counted one is the error.
static void read_behind(const char *mode, off_t pos, int asked)
{
   ResMgr::Set("net:max-retries", 0, "3");
   ResMgr::Set("net:reconnect-interval-base", 0, "0");
   const HttpServer server = reply_server(mode);
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   fa->RereadManual();
   fa->Open("f", FA::RETRIEVE, pos);
   Buffer buf;
   Result r;
   const double deadline = now() + 20;
   while(now() < deadline) {
      step();
      take_from_start(fa.get_non_const());
      const int res = fa->Read(&buf, 0x10000);
      // and at once after it, before the next request goes out
      take_from_start(fa.get_non_const());
      if(res > 0 || res == FA::DO_AGAIN)
         continue;
      r.code = res;
      if(res < 0)
         r.err.set(fa->StrError(res));
      break;
   }
   check_refused(r, "max-retries exceeded");
   xstring requests;
   requests_of(server, requests);
   CHECK(count_of(requests, "GET\n") == asked);
   if(failures)
      fprintf(stderr, "  %d requests\n", count_of(requests, "GET\n"));
}
// The part ends before the position of the first request: each try is counted.
static void http_part_behind() { read_behind("pieces-behind", 10, 3); }
// From 0 the first try gets further than any before it, so it is not counted:
// that one and three counted ones.
static void http_part_behind_no_ranges() { read_behind("pieces-none", 0, 4); }
static void http_part_behind_use_range_no()
{
   ResMgr::Set("http:use-range", 0, "no");
   read_behind("pieces-unsaid", 0, 4);
}

// The same through a file copy. (A try which is waited for is sent after the
// copy has gone back to the start.)
static void http_part_behind_copy()
{
   ResMgr::Set("net:max-retries", 0, "3");
   ResMgr::Set("net:reconnect-interval-base", 0, "1");
   const HttpServer server = reply_server("pieces-none");
   FileCopyPeer *const src = new FileCopyPeerFA(net_session("http", server.port), "f", FA::RETRIEVE);
   SMTaskRef<FileCopy> copy(FileCopy::New(src, new FileCopyPeerMemory(1000), false));
   const double deadline = now() + 20;
   while(!copy->Done() && !copy->Error() && now() < deadline)
      step();
   CHECK(copy->Error() && strstr(copy->ErrorText(), "max-retries exceeded"));
   xstring requests;
   requests_of(server, requests);
   CHECK(count_of(requests, "GET\n") == 4);
   if(failures)
      fprintf(stderr, "  %d requests, error \"%.200s\"\n", count_of(requests, "GET\n"),
              copy->Error() ? copy->ErrorText() : "");
}

// Parts which begin before what was asked for, but end further on each time,
// are not counted (one counted try would be the error here), also when the
// reader moves back to the start of each of them.
static void http_part_early(off_t pos, const char *asked)
{
   ResMgr::Set("net:max-retries", 0, "1");
   const HttpServer server = reply_server("pieces-early");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   fa->Open("f", FA::RETRIEVE, pos);
   char file[] = "....................";
   off_t end = pos;
   Result r;
   const double deadline = now() + 20;
   while(now() < deadline) {
      step();
      if(fa->GetRealPos() < fa->GetPos())
         fa->SeekReal();
      const off_t at = fa->GetPos();
      Buffer buf;
      const int res = fa->Read(&buf, 0x10000);
      if(res > 0) {
         buf.SpaceAdd(res);
         const char *b;
         int len;
         buf.Get(&b, &len);
         end = at + len;
         CHECK(end <= 20);
         if(end <= 20)
            memcpy(file + at, b, static_cast<size_t>(len));
         continue;
      }
      if(res == FA::DO_AGAIN)
         continue;
      r.code = res;
      if(res < 0)
         r.err.set(fa->StrError(res));
      break;
   }
   CHECK(r.code == 0);
   CHECK(end == 20);
   CHECK(!strcmp(file + pos, "abcdefghijklmnopqrst" + pos));
   xstring requests;
   requests_of(server, requests);
   CHECK(requests.eq(asked));
   if(failures) {
      tell(r);
      fprintf(stderr, "  end %lld, \"%s\", requests:\n%s", static_cast<long long>(end), file, requests.get());
   }
}
static void http_part_early_several()
{
   http_part_early(2, "GET\n1 2-19\nGET\n2 7-19\nGET\n3 12-19\nGET\n4 17-19\n");
}
static void http_part_early_from_middle()
{
   http_part_early(10, "GET\n1 10-19\nGET\n2 15-19\n");
}

// A task reads and the scheduler sleeps while there is nothing to do, as in
// lftp itself: the request for the next part does not wait for some other timer.
static void http_part_many()
{
   const HttpServer server = reply_server("parts-large");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   fa->Open("f", FA::RETRIEVE, PARTS_FROM);
   SMTaskRef<IOBuffer> reader(new IOBufferFileAccess(fa.get_non_const()));
   const double start = now();
   while(!reader->Eof() && !reader->Error() && now() < start + 20) {
      SMTask::Schedule();
      SMTask::Block();
   }
   const double took = now() - start;
   CHECK(reader->Eof() && !reader->Error());
   // (a part which waits takes seconds, all of them together take none)
   CHECK(took < 20);
   const char *data;
   int len;
   reader->Get(&data, &len);
   xstring want;
   large_file(want, PARTS_FROM, MANY_PARTS * PART_SIZE);
   CHECK(len == static_cast<int>(want.length()) && data && !memcmp(data, want.get(), want.length()));
   xstring requests;
   requests_of(server, requests);
   CHECK(count_of(requests, "GET\n") == MANY_PARTS);
   if(failures)
      fprintf(stderr, "  %d bytes, %d requests, %.1f s, error \"%.200s\"\n", len, count_of(requests, "GET\n"), took,
              reader->Error() ? reader->ErrorText() : "");
}
#undef REST

// A range which cannot be satisfied ends a resumed download only if the file
// has just that size.
static void http_416(const char *mode, off_t pos, const char *requests)
{
   const HttpServer server = reply_server(mode);
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   Result r;
   read_from(fa.get_non_const(), "f", pos, r);
   CHECK(r.code == 0 && r.data.length() == 0);
   xstring notes;
   requests_of(server, notes);
   CHECK(notes.eq(requests));
   if(failures)
      tell(r);
}

static void http_416_complete() { http_416("416-complete", 20, "GET\n"); }
static void http_416_without_size() { http_416("416-silent", 20, "GET\nGET\n"); }
// The files after a refused question are still asked about.
static void http_416_info()
{
   ResMgr::Set("http:use-propfind", 0, "yes");
   const HttpServer server = reply_server("416-info");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   FileSet set;
   static const char *const names[] = { "f", "g" };
   for(int i = 0; i < 2; i++) {
      FileInfo *fi = new FileInfo(names[i]);
      fi->Need(fi->SIZE);
      set.Add(fi);
   }
   fa->GetInfoArray(&set);
   Result r;
   finish(fa.get_non_const(), r);
   CHECK(r.code == 0);
   const FileInfo *g = set.FindByName("g");
   CHECK(g && g->Has(g->SIZE) && g->size == 7);
   fa->Close();
}

static const char CUT_GZIP[] = "compressed data of the server ends too early";

// The sizes of "f" and "g", asked for with PROPFIND.
static void http_sizes(const char *mode, bool known, int requests_expected)
{
   ResMgr::Set("http:use-propfind", 0, "yes");
   ResMgr::Set("net:max-retries", 0, "3");
   ResMgr::Set("net:reconnect-interval-base", 0, "0");
   const HttpServer server = reply_server(mode);
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   FileSet set;
   static const char *const names[] = { "f", "g" };
   for(int i = 0; i < 2; i++) {
      FileInfo *fi = new FileInfo(names[i]);
      fi->Need(fi->SIZE);
      set.Add(fi);
   }
   fa->GetInfoArray(&set);
   Result r;
   finish(fa.get_non_const(), r, 8);
   const FileInfo *f = set.FindByName("f");
   const FileInfo *g = set.FindByName("g");
   if(known) {
      CHECK(r.code == 0);
      CHECK(f && f->Has(f->SIZE) && f->size == 7);
      CHECK(g && g->Has(g->SIZE) && g->size == 9);
   } else {
      CHECK(r.code != TIMED_OUT && r.code < 0);
      CHECK(strstr(r.err, CUT_GZIP));
   }
   xstring requests;
   requests_of(server, requests);
   CHECK(count_of(requests, "PROPFIND\n") == requests_expected);
   if(failures) {
      tell(r);
      fprintf(stderr, "%s", requests.get());
   }
   fa->Close();
}
// an answer which is cut part-way is read again from its start
static void http_propfind_cut() { http_sizes("propfind-cut", true, 3); }
// the places where compressed answers were cut are counted for each file
static void http_propfind_cut_each_file() { http_sizes("propfind-gzip-cut-each", true, 4); }
static void http_propfind_cut_elsewhere() { http_sizes("propfind-gzip-cut-moving", false, 3); }

static void http_416_unasked() { http_refused("416-unasked", "range which was not asked for"); }

// No change has a range: with such a reply it was not done.
static void http_416_change()
{
   static const struct {
      FA::open_mode mode;
      const char *method;
   } changes[] = {
      { FA::STORE, "PUT\n" }, { FA::MAKE_DIR, "MKCOL\n" }, { FA::RENAME, "MOVE\n" }, { FA::REMOVE_DIR, "DELETE\n" },
   };
   ResMgr::Set("http:use-mkcol", 0, "yes");
   for(size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
      const HttpServer server = reply_server("416-change");
      SMTaskRef<FileAccess> fa(net_session("http", server.port));
      Result r;
      if(changes[i].mode == FA::STORE) {
         fa->SetSize(1);
         fa->Open("f", FA::STORE);
         bool written = false;
         const double deadline = now() + 8;
         while(now() < deadline) {
            step();
            const int res = written ? fa->StoreStatus() : fa->Write("x", 1);
            if(!written && res == 1)
               written = true;
            else if(res != FA::DO_AGAIN && res != FA::IN_PROGRESS) {
               r.code = res;
               break;
            }
         }
      } else {
         if(changes[i].mode == FA::RENAME)
            fa->Open2("f", "g", FA::RENAME);
         else
            fa->Open("dir", changes[i].mode);
         finish(fa.get_non_const(), r, 8);
      }
      xstring notes;
      requests_of(server, notes);
      const bool refused = r.code < 0 && r.code != TIMED_OUT;
      CHECK(refused);
      CHECK(strstr(notes, changes[i].method) != 0);
      if(failures)
         fprintf(stderr, "  %s: code %d, requests \"%.100s\"\n", changes[i].method, r.code, notes.get());
   }
}

// Compressed bodies.

// The file of the "gzip-" modes from `pos` on, and nothing else.
static void gzip_file(const char *mode, off_t pos = 0)
{
   ResMgr::Set("net:max-retries", 0, "3");
   Result r;
   http_fetch(mode, r, pos);
   CHECK(r.code == 0);
   CHECK(r.data.length() == Z_SIZE - static_cast<size_t>(pos));
   size_t wrong = 0;
   for(size_t i = 0; i < r.data.length(); i++)
      wrong += (r.data[i] != (i + pos < 4 ? "head"[i + pos] : 'z'));
   CHECK(wrong == 0);
   if(failures)
      tell(r);
}

// The download fails; with `what`, for that reason.
static void gzip_fails(const char *mode, const char *what = 0, off_t pos = 0)
{
   Result r;
   http_fetch(mode, r, pos);
   CHECK(r.code != TIMED_OUT);
   CHECK(r.code < 0);
   CHECK(!what || strstr(r.err, what));
   if(failures)
      tell(r);
}

static void http_gzip_resume() { gzip_file("gzip-whole", 30000); }
static void http_gzip_lost() { gzip_file("gzip-lost"); }
static void http_gzip_lost_416() { gzip_file("gzip-lost-416"); }
static void http_gzip_resume_416() { gzip_file("gzip-resume-416", 30000); }
static void http_gzip_lost_refused() { gzip_fails("gzip-lost-refused", "range which was not asked for"); }
static void http_gzip_range_part() { gzip_fails("gzip-range-part", "part of the compressed file", 100); }
static void http_gzip_short_close() { gzip_fails("gzip-short-close"); }

// As a file copy reads: what comes again from the start is taken from there.
// The number of requests which were made.
static int reread(const char *mode)
{
   ResMgr::Set("net:max-retries", 0, "3");
   const HttpServer server = reply_server(mode);
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   fa->RereadManual();
   fa->Open("f", FA::RETRIEVE);
   Buffer buf;
   int code = TIMED_OUT;
   const double deadline = now() + 10;
   while(now() < deadline) {
      step();
      if(fa->GetRealPos() == 0 && fa->GetPos() > 0)
         fa->SeekReal();
      const int res = fa->Read(&buf, 0x10000);
      if(res >= 0 || res == FA::DO_AGAIN) {
         if(res == 0) {
            code = 0;
            break;
         }
         continue;
      }
      code = res;
      CHECK(strstr(fa->StrError(res), CUT_GZIP));
      break;
   }
   CHECK(code < 0 && code != TIMED_OUT);
   if(failures)
      fprintf(stderr, "  code %d\n", code);
   xstring requests;
   requests_of(server, requests);
   return count_of(requests, "GET\n");
}

static void http_gzip_short_close_reread() { reread("gzip-short-close"); }
static void http_gzip_short_moving_reread() { CHECK(reread("gzip-short-moving") == 3); }

// A body of which nothing came is no place where it was cut: it is asked for
// again as often as net:max-retries says.
static void http_gzip_nothing_twice() { gzip_file("gzip-nothing-twice"); }
static void http_gzip_nothing_tries()
{
   ResMgr::Set("net:max-retries", 0, "3");
   const HttpServer server = reply_server("gzip-nothing-close");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   Result r;
   read_from(fa.get_non_const(), "f", 0, r);
   CHECK(r.code != TIMED_OUT && r.code < 0);
   xstring requests;
   requests_of(server, requests);
   CHECK(count_of(requests, "GET\n") == 3);
   if(failures) {
      tell(r);
      fprintf(stderr, "%s", requests.get());
   }
}

static void http_gzip_short_close_once() { gzip_file("gzip-short-close-once"); }
static void http_gzip_short_chunked() { gzip_fails("gzip-short-chunked", CUT_GZIP); }
static void http_gzip_short_length() { gzip_fails("gzip-short-length", CUT_GZIP); }
static void http_gzip_short_trailer() { gzip_fails("gzip-short-trailer", CUT_GZIP); }
static void http_gzip_nothing_close() { gzip_fails("gzip-nothing-close"); }
static void http_gzip_nothing_length() { http_gives("gzip-nothing-length", ""); }
static void http_gzip_nothing_chunked() { http_gives("gzip-nothing-chunked", ""); }
static void http_gzip_bad_end() { gzip_fails("gzip-bad-end", "zlib inflate error"); }

// What follows the compressed stream is taken as it is.
static void gzip_followed(const char *mode, const char *rest, size_t len)
{
   Result r;
   http_fetch(mode, r);
   CHECK(r.code == 0);
   CHECK(r.data.length() == Z_SIZE + len);
   CHECK(r.data.length() == Z_SIZE + len && !memcmp(r.data.get() + Z_SIZE, rest, len));
   if(failures)
      tell(r);
}

static void http_gzip_members()
{
   const Gzip second("tail", 4);
   gzip_followed("gzip-members", second.get(), second.length());
}

static void http_gzip_zeros()
{
   static const char zeros[100] = { 0 };
   gzip_followed("gzip-zeros", zeros, sizeof(zeros));
}

// Header fields.
static void http_encoding_continue() { http_gives("encoding-continue", "hello"); }
static void http_length_differ() { http_refused("length-differ", BAD_FORMAT); }
static void http_length_twice() { http_gives("length-twice", "hello"); }
static void http_length_continue() { http_gives("length-continue", "hello"); }
static void http_length_continue_close() { http_gives("length-continue-close", "hello"); }
static void http_blank_after_chunked() { http_gives("blank-after-chunked", "hello"); }
static void http_tab_before_chunked() { http_gives("tab-before-chunked", "hello"); }
static void http_header_line_64k() { http_gives("header-line-64k", "hello"); }
static void http_header_line_over_64k() { http_refused("header-line-over-64k", LONG_LINE); }

// A long trailer, and the connection is used again.
static void http_trailer_long()
{
   const HttpServer server = reply_server("trailer-long");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   Result r;
   read_from(fa.get_non_const(), "f", 0, r);
   CHECK(r.code == 0 && r.data.eq("connection 1 request 1"));
   fa->Close();
   read_from(fa.get_non_const(), "g", 0, r);
   CHECK(r.code == 0 && r.data.eq("connection 1 request 2"));
   if(failures)
      tell(r);
}

// A removal of an empty directory is asked about with PROPFIND.
static void http_rmdir(const char *mode, bool removed)
{
   const HttpServer server = reply_server(mode);
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   fa->Open("dir", FA::REMOVE_DIR);
   Result r;
   finish(fa.get_non_const(), r);
   xstring notes;
   requests_of(server, notes);
   CHECK(notes.begins_with("PROPFIND\n"));
   CHECK(removed ? r.code == 0 : r.code < 0 && r.code != TIMED_OUT);
   CHECK((strstr(notes, "DELETE") != 0) == removed);
   if(failures)
      fprintf(stderr, "  %s: code %d, error \"%.200s\", requests \"%.100s\"\n", case_name, r.code, r.err.get(),
              notes.get());
}

static void http_rmdir_empty() { http_rmdir("rmdir-empty", true); }
static void http_rmdir_nameless() { http_rmdir("rmdir-nameless", false); }
static void http_rmdir_wrapped() { http_rmdir("rmdir-wrapped", false); }
static void http_rmdir_after() { http_rmdir("rmdir-after", false); }
static void http_rmdir_nested() { http_rmdir("rmdir-nested", false); }
static void http_rmdir_split_first() { http_rmdir("rmdir-split-first", false); }
static void http_rmdir_split_middle() { http_rmdir("rmdir-split-middle", false); }

static FileSet *http_list(const char *mode, Result &r)
{
   ResMgr::Set("http:use-propfind", 0, "yes");
   const HttpServer server = reply_server(mode);
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   FileSet *set = list(fa.get_non_const(), r);
   CHECK(r.code == 0 && set != 0);
   if(!set)
      fprintf(stderr, "  %s: code %d, error \"%.200s\"\n", case_name, r.code, r.err.get());
   return set;
}

// The entry `name` of `set` is a file of `size` bytes.
static void check_file(const FileSet *set, const char *name, long long size)
{
   const FileInfo *fi = set ? set->FindByName(name) : 0;
   CHECK(fi != 0);
   if(!fi)
      return;
   CHECK(fi->Has(fi->TYPE) && fi->filetype == fi->NORMAL);
   CHECK(fi->Has(fi->SIZE) && fi->size == size);
   CHECK(!fi->Has(fi->USER));
}

static void http_list_entry(const char *mode, const char *name, long long size)
{
   Result r;
   Ref<FileSet> set(http_list(mode, r));
   check_file(set.get(), name, size);
   CHECK(set && set->count() == 1);
}

static void http_list_nameless() { http_list_entry("list-nameless", "a", 7); }
static void http_list_after() { http_list_entry("list-after", "f", 5); }
static void http_list_nested() { http_list_entry("list-nested", "a", 5); }
static void http_list_no_path() { http_list_entry("list-no-path", "a", 7); }

static void http_list_wrapped()
{
   Result r;
   Ref<FileSet> set(http_list("list-wrapped", r));
   const FileInfo *fi = set ? set->FindByName("a") : 0;
   CHECK(fi != 0);
   CHECK(fi && !fi->Has(fi->USER));
}

// A listing with an entry left out says so: nothing is deleted on its strength.
static void http_list_marked(const char *mode)
{
   Result r;
   Ref<FileSet> set(http_list(mode, r));
   CHECK(set && set->HasRejectedLines());
   CHECK(set && !set->FindByName("sub") && !set->FindByName("y"));
}

static void http_list_split_first() { http_list_marked("list-split-first"); }
static void http_list_split_middle() { http_list_marked("list-split-middle"); }
static void http_list_only_nameless() { http_list_marked("list-only-nameless"); }

static void http_list_5000()
{
   Result r;
   Ref<FileSet> set(http_list("list-5000", r));
   CHECK(set && set->count() >= 5000);
   check_file(set.get(), "file-04999", 4999);
}

static void http_html_anchor_at_end()
{
   Result r;
   const HttpServer server = reply_server("html-anchor-at-end");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   Ref<FileSet> set(list(fa.get_non_const(), r));
   CHECK(r.code == 0 && set);
   CHECK(set && set->FindByName("x") && set->FindByName("y"));
}

static void http_html_odd_links()
{
   Result r;
   const HttpServer server = reply_server("html-odd-links");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   Ref<FileSet> set(list(fa.get_non_const(), r));
   CHECK(r.code == 0 && set);
   CHECK(set && set->FindByName("f"));
   const FileInfo *link = set ? set->FindByName("l") : 0;
   CHECK(link && link->Has(link->SYMLINK_DEF) && !xstrcmp(link->symlink, "t"));
}

// Directory names add up: each is limited, how many there are is not.
static void long_dir_exclude()
{
   struct rlimit limit = { 256u << 10, 256u << 10 };
   setrlimit(RLIMIT_STACK, &limit);
   xstring prefix;
   fill(prefix, 'd', 512u << 10);
   FileSet set;
   FileInfo *fi = new FileInfo("sub");
   fi->SetType(fi->DIRECTORY);
   set.Add(fi);
   set.Add(new FileInfo("kept"));
   PatternSet exclude;
   exclude.Add(PatternSet::EXCLUDE, new PatternSet::Glob("sub/"));
   set.Exclude(prefix, &exclude);
   CHECK(set.count() == 1 && set.FindByName("kept"));
}

// ---------------------------------------------------------------------------
// The PROPFIND parser and the dates, called directly
// ---------------------------------------------------------------------------

#ifndef WITH_MODULES
static FileSet *parse_doc(const char *doc)
{
   return HttpListInfo::ParseProps(doc, static_cast<int>(strlen(doc)), "/dir");
}

#define ASK(f, doc) HttpListInfo::f(doc, static_cast<int>(strlen(doc)), "/dir/")

// What a document says which cannot be told apart is not acted on.
static void check_doubtful(const char *doc)
{
   CHECK(ASK(ParseEmptiness, doc) == HttpListInfo::EMPTINESS_UNKNOWN);
   CHECK(ASK(ParseKind, doc) == HttpListInfo::KIND_UNKNOWN);
}

static void propfind_nameless_first()
{
   Ref<FileSet> set(parse_doc(DOC_NAMELESS));
   check_file(set.get(), "a", 7);
   CHECK(set && set->count() == 1);
   check_doubtful(DOC_NAMELESS);
}

static void propfind_wrapped_response()
{
   Ref<FileSet> set(parse_doc(DOC_WRAPPED));
   const FileInfo *fi = set ? set->FindByName("a") : 0;
   CHECK(fi && !fi->Has(fi->USER));
   check_doubtful(DOC_WRAPPED);
}

static void propfind_properties_outside()
{
   Ref<FileSet> set(parse_doc(DOC_AFTER));
   check_file(set.get(), "f", 5);
   const FileInfo *fi = set ? set->FindByName("f") : 0;
   CHECK(fi && !fi->Has(fi->DATE));
}

static void propfind_nested_response()
{
   Ref<FileSet> set(parse_doc(DOC_NESTED));
   check_file(set.get(), "a", 5);
   CHECK(set && set->count() == 1);
   check_doubtful(DOC_NESTED);
}

static void propfind_href_without_path()
{
   static const char doc[] = XML_HEAD "<response><href>ftp://h</href></response>" XML_DIR_SELF XML_TAIL;
   Ref<FileSet> set(parse_doc(doc));
   CHECK(set && set->count() == 1);
   check_doubtful(doc);
}

// A status which holds elements cannot be read.
static void propfind_status_with_element()
{
   static const char doc[] = XML_HEAD "<response><href>/dir/</href>" XML_COLL
      "<status><x>HTTP/1.1 404 Not Found</x></status></response>" XML_TAIL;
   check_doubtful(doc);
   static const char propstat[] = XML_HEAD "<response><href>/dir/</href><propstat><prop><resourcetype/></prop>"
      "<status><x>HTTP/1.1 200 OK</x></status></propstat></response>" XML_TAIL;
   CHECK(ASK(ParseKind, propstat) == HttpListInfo::KIND_UNKNOWN);
}

static void propfind_long_name()
{
   xstring doc, name;
   fill(name, 'n', NAME_LIMIT + 1);
   doc.vset(XML_HEAD XML_DIR_SELF "<response><href>/dir/", name.get(), "</href></response>"
            "<response><href>/dir/a</href></response>" XML_TAIL, (const char *)0);
   Ref<FileSet> set(parse_doc(doc));
   CHECK(set && set->FindByName("a") && !set->FindByName(name));
   CHECK(set && set->HasRejectedLines());
   CHECK(ASK(ParseEmptiness, doc) == HttpListInfo::DIR_NOT_EMPTY);
}

static void propfind_negative_length()
{
   static const char doc[] = XML_HEAD "<response><href>/dir/f</href>" XML_FILE("-5") "</response>" XML_TAIL;
   Ref<FileSet> set(parse_doc(doc));
   const FileInfo *fi = set ? set->FindByName("f") : 0;
   CHECK(fi && !fi->Has(fi->SIZE));
}

static void propfind_answers()
{
   static const char empty[] = XML_HEAD XML_DIR_SELF XML_TAIL;
   static const char full[] = XML_HEAD XML_DIR_SELF "<response><href>/dir/a</href></response>" XML_TAIL;
   static const char file[] = XML_HEAD "<response><href>/dir</href>" XML_FILE("5") "</response>" XML_TAIL;
   CHECK(ASK(ParseEmptiness, empty) == HttpListInfo::DIR_EMPTY);
   CHECK(ASK(ParseEmptiness, full) == HttpListInfo::DIR_NOT_EMPTY);
   CHECK(ASK(ParseKind, empty) == HttpListInfo::COLLECTION);
   CHECK(HttpListInfo::ParseKind(file, sizeof(file) - 1, "/dir") == HttpListInfo::NO_COLLECTION);
}

static void propfind_split_name()
{
   check_doubtful(DOC_SPLIT_FIRST);
   check_doubtful(DOC_SPLIT_MIDDLE);
   static const char file[] = XML_HEAD "<response><href><x>y</x>/dir</href>" XML_FILE("5") "</response>" XML_TAIL;
   CHECK(HttpListInfo::ParseKind(file, sizeof(file) - 1, "/dir") == HttpListInfo::KIND_UNKNOWN);
   const char *const docs[] = { DOC_SPLIT_FIRST, DOC_SPLIT_MIDDLE };
   for(int i = 0; i < 2; i++) {
      Ref<FileSet> set(parse_doc(docs[i]));
      CHECK(set && set->count() == 0 && set->HasRejectedLines());
   }
}

static bool marked(const char *doc, const char *dir = "/dir")
{
   Ref<FileSet> set(HttpListInfo::ParseProps(doc, static_cast<int>(strlen(doc)), dir));
   return set && set->HasRejectedLines();
}

static void propfind_left_out()
{
   CHECK(marked(DOC_NAMELESS));
   CHECK(marked(DOC_NESTED));
   CHECK(marked(XML_HEAD XML_DIR_SELF "<response/>" XML_TAIL));
   CHECK(marked(XML_HEAD XML_DIR_SELF "<response><href>/dir/a</href><href>/dir/b</href></response>" XML_TAIL));
   // a name without a path, or the root, for another directory than the root
   CHECK(marked(XML_HEAD XML_DIR_SELF "<response><href>ftp://h</href></response>" XML_TAIL));
   CHECK(marked(XML_HEAD XML_DIR_SELF "<response><href>http://h</href></response>" XML_TAIL));
   CHECK(!marked(XML_HEAD XML_DIR_SELF "<response><href>/dir/a</href></response>" XML_TAIL));
   // the listed directory itself
   static const char *const roots[] = {
      XML_HEAD "<response><href>http://h</href>" XML_COLL "</response><response><href>/a</href></response>" XML_TAIL,
      XML_HEAD "<response><href>/</href>" XML_COLL "</response><response><href>/a</href></response>" XML_TAIL,
      XML_HEAD "<response><href>ftp://h</href></response><response><href>/a</href></response>" XML_TAIL,
   };
   for(int i = 0; i < 3; i++) {
      CHECK(!marked(roots[i], "/"));
      CHECK(!marked(roots[i], "~"));
   }
}

// A date outside the years 1 to 9999 is no date.
static void date_years()
{
   CHECK(Http::atotm("Thu, 29 Jan 1998 22:12:57 GMT") != Http::ATOTM_ERROR);
   CHECK(Http::atotm("Fri, 31 Dec 9999 23:59:59 GMT") != Http::ATOTM_ERROR);
   CHECK(Http::atotm("Thu, 29 Jan 0000 22:12:57 GMT") == Http::ATOTM_ERROR);
   static const char page[] = "<a href=\"f\">f</a> 5 29-Jan-123456789\n<a href=\"g\">g</a> 5 29-Jan-1998\n";
   const HttpServer server = reply_server("chunked");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   Ref<FileSet> set(fa->ParseLongList(page, sizeof(page) - 1));
   const FileInfo *f = set ? set->FindByName("f") : 0;
   const FileInfo *g = set ? set->FindByName("g") : 0;
   CHECK(f && !f->Has(f->DATE));
   CHECK(g && g->Has(g->DATE));
}
#endif // !WITH_MODULES

// An upload of a file with such a date sends none.
static void date_far_upload()
{
   const HttpServer server = reply_server("chunked");
   SMTaskRef<FileAccess> fa(net_session("http", server.port));
   fa->SetSize(1);
   fa->SetDate(static_cast<time_t>(0x0FFFFFFFFFFFFFFFLL));   // no year holds it
   fa->Open("f", FA::STORE);
   const double deadline = now() + 8;
   xstring notes;
   notes.set("");
   while(now() < deadline && !strstr(notes, "PUT")) {
      step();
      fa->Write("x", 1);
      requests_of(server, notes);
   }
   CHECK(strstr(notes, "PUT") != 0);
}

struct Case {
   const char *name;
   void (*run)();
};

static const Case cases[] = {
#define CASE(f) { #f, f }
   // HTTP replies which are refused or survived
   CASE(http_chunk_negative_gzip), CASE(http_chunk_negative_gzip_short), CASE(http_chunk_negative), CASE(http_chunk_sign), CASE(http_chunk_space),
   CASE(http_chunk_0x), CASE(http_chunk_17_digits), CASE(http_chunk_empty), CASE(http_chunk_junk),
   CASE(http_chunk_top_bit), CASE(http_chunk_line_endless),
   CASE(http_header_line_endless), CASE(http_header_line_long), CASE(http_header_endless),
   CASE(http_continue_endless), CASE(http_trailer_endless), CASE(http_location_long_scheme),
   CASE(http_header_line_12m),
#if USE_SSL
   CASE(http_tunnel_header_endless),
#endif
   CASE(http_length_negative), CASE(http_length_overflow), CASE(http_range_ahead), CASE(http_range_reversed),
   CASE(http_range_negative), CASE(http_range_overflow), CASE(http_range_size_negative),
   CASE(http_challenge_empty), CASE(http_challenge_scheme_only), CASE(http_challenge_no_params),
   CASE(http_challenge_empty_values), CASE(http_challenge_qop_unusable),
   CASE(http_rmdir_nameless), CASE(http_rmdir_wrapped), CASE(http_rmdir_after), CASE(http_rmdir_nested),
   CASE(http_list_nameless), CASE(http_list_wrapped), CASE(http_list_after), CASE(http_list_nested),
   CASE(http_list_no_path), CASE(http_html_anchor_at_end), CASE(http_html_odd_links),
   CASE(long_dir_exclude), CASE(date_far_upload),
#ifndef WITH_MODULES
   CASE(propfind_nameless_first), CASE(propfind_wrapped_response), CASE(propfind_properties_outside),
   CASE(propfind_nested_response), CASE(propfind_href_without_path), CASE(propfind_status_with_element),
   CASE(propfind_long_name), CASE(propfind_negative_length), CASE(propfind_answers), CASE(date_years),
   CASE(propfind_split_name), CASE(propfind_left_out),
#endif
   // what a valid HTTP server may send
   CASE(http_chunked), CASE(http_chunk_digits), CASE(http_chunk_padded), CASE(http_chunk_extension),
   CASE(http_chunk_trailer), CASE(http_keep_alive), CASE(http_chunked_gzip), CASE(http_chunked_gzip_large),
   CASE(http_gzip_length), CASE(http_gzip_length_large), CASE(http_gzip_close_large), CASE(http_gzip_split),
   CASE(http_length_32bit), CASE(http_range_resume), CASE(http_range_behind), CASE(http_long_headers),
   CASE(http_post_redirect), CASE(http_error_text), CASE(http_challenge_qop_list), CASE(http_rmdir_empty), CASE(http_list_5000),
   // parts, compressed bodies and header fields
   CASE(http_auth_many_params),
   CASE(http_range_unknown_size), CASE(http_range_missing), CASE(http_range_multipart),
   CASE(http_range_unasked_part), CASE(http_range_short), CASE(http_range_other_unit), CASE(http_range_items), CASE(http_range_last_unset),
   CASE(http_range_nothing), CASE(http_range_nothing_chunked), CASE(http_range_end_one_high),
   CASE(http_range_end_beyond), CASE(http_range_end_beyond_length), CASE(http_range_limit),
   CASE(http_part_short), CASE(http_part_short_keep_alive), CASE(http_part_short_chunked),
   CASE(http_part_short_ended_by_close), CASE(http_part_short_size_told_once), CASE(http_part_short_then_whole),
   CASE(http_part_limit), CASE(http_part_short_of_limit), CASE(http_part_repeated), CASE(http_part_nothing_in_it),
   CASE(http_part_nothing_in_chunks), CASE(http_part_behind), CASE(http_part_many),
   CASE(http_part_behind_no_ranges), CASE(http_part_behind_use_range_no), CASE(http_part_behind_copy),
   CASE(http_part_early_several), CASE(http_part_early_from_middle),
   CASE(http_416_complete), CASE(http_416_without_size), CASE(http_416_unasked), CASE(http_416_change), CASE(http_416_info),
   CASE(http_propfind_cut), CASE(http_propfind_cut_each_file), CASE(http_propfind_cut_elsewhere),
   CASE(http_gzip_short_moving_reread), CASE(http_gzip_nothing_twice), CASE(http_gzip_nothing_tries),
   CASE(http_gzip_resume), CASE(http_gzip_lost), CASE(http_gzip_lost_416), CASE(http_gzip_resume_416),
   CASE(http_gzip_lost_refused), CASE(http_gzip_range_part), CASE(http_gzip_short_close),
   CASE(http_gzip_short_close_once), CASE(http_gzip_short_close_reread), CASE(http_gzip_short_chunked), CASE(http_gzip_short_length),
   CASE(http_gzip_short_trailer), CASE(http_gzip_nothing_close), CASE(http_gzip_nothing_length),
   CASE(http_gzip_nothing_chunked), CASE(http_gzip_bad_end), CASE(http_gzip_members), CASE(http_gzip_zeros),
   CASE(http_encoding_continue), CASE(http_length_differ), CASE(http_length_twice), CASE(http_length_continue),
   CASE(http_length_continue_close),
   CASE(http_blank_after_chunked), CASE(http_tab_before_chunked), CASE(http_header_line_64k),
   CASE(http_header_line_over_64k), CASE(http_trailer_long),
   CASE(http_rmdir_split_first), CASE(http_rmdir_split_middle), CASE(http_list_split_first),
   CASE(http_list_split_middle), CASE(http_list_only_nameless),
   CASE(sftp_length_mismatch), CASE(sftp_length_huge), CASE(sftp_length_negative), CASE(sftp_string_length),
   CASE(sftp_handle_length), CASE(sftp_version_short), CASE(sftp_ace_count), CASE(sftp_extended_count),
   CASE(sftp_data_too_long), CASE(sftp_attrs_for_open), CASE(sftp_data_for_readdir), CASE(sftp_name_for_read),
   CASE(sftp_pty_line_long), CASE(sftp_pty_line_endless), CASE(sftp_greeting_pty_line),
   CASE(sftp_longname_long), CASE(sftp_name_too_long), CASE(sftp_home_too_long), CASE(sftp_symlink_too_long),
   CASE(sftp_negative_size),
   CASE(fish_greeting_line), CASE(fish_reply_endless), CASE(fish_reply_line), CASE(fish_pty_line),
   CASE(fish_long_name), CASE(fish_home_too_long), CASE(fish_many_reply_lines),
   CASE(ls_long_line), CASE(ls_line_length), CASE(ls_negative_size), CASE(listed_name_too_long),
   CASE(ftp_epsv_port_large), CASE(ftp_cepr_no_paren), CASE(ftp_cepr_bad_address), CASE(ftp_cepr_bad_address_v6),
   CASE(ftp_cepr_port_large), CASE(ftp_cepr_port_zero), CASE(ftp_cepr_private), CASE(ftp_cepr_public),
   CASE(ftp_cepr_reserved), CASE(ftp_cepr_multicast), CASE(ftp_cepr_unique_local),
   CASE(ftp_short_lines), CASE(ftp_greeting_endless_line), CASE(ftp_reply_line_long), CASE(ftp_bare_lf_flood),
   CASE(ftp_pwd_long), CASE(ftp_pwd_home_too_long), CASE(ftp_mlst_facts_long), CASE(ftp_auth_args_long),
   CASE(ftp_multiline_error_long), CASE(ftp_netkey_long_challenge), CASE(ftp_skey_huge_sequence),
   CASE(ftp_deep_path), CASE(ftp_proxy_bare_lf), CASE(ftp_proxy_line_endless), CASE(ftp_proxy_line_long),
   CASE(ftp_short_list_name), CASE(ftp_ls_eplf_line), CASE(ftp_ls_plain_line), CASE(ftp_ls_color_line),
   CASE(http_auth_bare_param), CASE(http_auth_no_params), CASE(http_auth_basic_bare), CASE(http_auth_long_qop),
   CASE(url_long_protocol), CASE(url_file_of_long_url), CASE(output_name_long), CASE(stdout_long_output),
   CASE(sftp_dates_listing), CASE(sftp_date_huge), CASE(sftp_date_year_10000), CASE(sftp_date_negative),
   CASE(sftp_date_v3_unasked), CASE(sftp_handle_too_long), CASE(sftp_idle_long_line), CASE(sftp_banner),
   CASE(iso_date_out_of_range), CASE(ls_date_range), CASE(ftp_ls_dates), CASE(ftp_mdtm_month_99),
   CASE(ftp_mdtm_year_9999), CASE(ftp_info_date_month_99), CASE(ftp_info_date_keeps_listed), CASE(ftp_utime_huge),
   CASE(ftp_utime_year_10000), CASE(ftp_utime_negative), CASE(ftp_copy_month_99), CASE(ftp_bare_lf_many), CASE(ftp_ls_negative_sizes),
   CASE(ftp_list_negative_size),
   // what a valid server may send
   CASE(sftp_name_at_limit), CASE(sftp_many_names), CASE(sftp_data_1m), CASE(sftp_data_17m),
   CASE(sftp_size_read_huge), CASE(sftp_bare_status), CASE(sftp_attributes_v3), CASE(sftp_attributes_v4),
   CASE(sftp_long_lines_legit), CASE(fish_long_lines_legit),
   CASE(ftp_epsv_ok), CASE(ftp_cepr_ok), CASE(ftp_pasv_private), CASE(ftp_long_lines_legit),
   CASE(ftp_lf_only_greeting), CASE(ftp_endless_multiline), CASE(ftp_netkey_legit), CASE(ftp_skey_legit),
   CASE(ftp_proxy_legit), CASE(ftp_ls_formats), CASE(http_auth_basic), CASE(http_auth_digest),
   CASE(http_auth_digest_no_realm),
   CASE(sftp_date_normal), CASE(sftp_handle_at_limit), CASE(sftp_attributes_v5), CASE(sftp_attributes_v6),
   CASE(sftp_smallest_names_v3), CASE(sftp_smallest_names_v4), CASE(ftp_mdtm_normal), CASE(ftp_utime_normal),
   CASE(ftp_bare_lf_then_crlf), CASE(ftp_lines_200), CASE(ftp_v6_epsv), CASE(ftp_v6_cepr),
   CASE(ftp_v6_cepr_unique_local), CASE(ftp_v6_cepr_mapped), CASE(ftp_mapped_pasv),
   CASE(ftp_mapped_pasv_private), CASE(ftp_mapped_cepr),
#ifndef WITH_MODULES
   CASE(ftp_data_address_rules),
#endif
#undef CASE
};

int main(int argc, char **argv)
{
   private_home(argv);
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
