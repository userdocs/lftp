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

// Which FTP listings are marked as having rejected lines
// (FileSet::HasRejectedLines). Listings as honest servers send them, with the
// lines which no parser needs, are not. ftp-mlsd has a long one.
// ftp-mirror-links has what is done with a marked listing. The OS/2 parser reads
// no line at all (it wants three numbers from a time of two), so such a listing
// is marked like any other which lftp reads as names only.

#include <config.h>
#include <stdio.h>
#include <string.h>
#include "FileAccess.h"
#include "FileSet.h"
#include "private-home.h"

char *program_name;
static int failures;

static const char *const honest_unix[] = {
   "total 16\r\n"
   "drwxr-xr-x   4 lav      root         1024 Feb 22 15:32 .\r\n"
   "drwxr-xr-x   4 lav      root         1024 Feb 22 15:32 ..\r\n"
   "-rw-r--r--   1 lav      root         1349 Feb  2 14:10 lftp.lsm\r\n"
   "drwxr-xr-x   4 lav      root         1024 Feb 22 15:32 lib\r\n"
   "lrwxrwxrwx   1 lav      root           33 Feb 14 17:45 ltconfig -> /usr/share/libtool/ltconfig\r\n",
   // `ls -h', an empty directory, and no group
   "total 4.0K\r\n-rw-r--r--   1 lav      4.0K Feb  2  2020 a b\r\n",
   "total 0\r\n",
   "",
   // STAT, with blank lines
   "Status of /pub:\r\n\r\n-rw-r--r--   1 lav root 1 Feb  2  2020 a\r\n   \r\n",
   "status of -l .:\r\ntotal 1,5M\r\n-rw-r--r--   1 lav root 1 Feb  2  2020 a\r\n",
   // the special files, beside the files
   "prw-r--r--   1 lav root       0 Feb  2  2020 fifo\r\n"
   "srwxrwxrwx+  1 lav root       0 Feb  2  2020 socket\r\n"
   "crw-rw----   1 root tty    4,   0 Feb  2  2020 tty0\r\n"
   "brw-rw----   1 root disk   8,   0 Feb  2  2020 sda\r\n"
   "Dr--r--r--   1 root root       0 Feb  2  2020 door\r\n"
   "-rw-r--r--   1 lav root       1 Feb  2  2020 a\r\n",
   0
};

static const char *const honest_other[] = {
   // NT
   "07-13-98  09:06PM       <DIR>          aix\r\n"
   "07-13-98  09:06PM       <DIR>          hpux\r\n"
   "03-18-98  06:01AM              2109440 nlxb318e.tar\r\n"
   "07-02-98  11:17AM                13844 Whatsnew.txt\r\n",
   // AS400 (with the column which the parser takes after the type), with the
   // line for the directory itself
   "ASUSER          8192 04/26/05 13:54:16 *DIR       x  dir/\r\n"
   "ASUSER          8192 04/26/05 13:57:34 *DIR       x  /\r\n"
   "ASUSER        365255 02/28/01 15:41:40 *STMF      x  readme.txt\r\n",
   // EPLF
   "+i774.71425,m951188401,/,\tusers\r\n"
   "+i774.49602,m917883130,r,s79126,\tjgr_www2.exe\r\n",
   // MacWebStar
   "drwxrwxr-x               folder        2 May 10 1996 network\r\n"
   "-rw-r--r--        0       16       16 Jan  5 1997 a.txt\r\n",
   // MLSD
   "Type=cdir;Modify=20021029173810;Perm=el;Unique=BP8AAjJufAA; /\r\n"
   "Type=pdir;Modify=20021029173810;Perm=el;Unique=BP8AAjJufAA; ..\r\n"
   "Type=dir;Modify=20010118144705;Perm=e;Unique=BP8AAjNufAA; bin\r\n"
   "Type=file;Size=12303;Modify=19970124132601;Perm=r;Unique=BP8AAo9ufAA; mailserv.FAQ\r\n",
   "modify=20161215062118;perm=flcdmpe;type=dir;UNIX.group=503;UNIX.mode=0700; directory-name\r\n"
   "modify=20161213121618;perm=adfrw;size=6369064;type=file;UNIX.group=503;UNIX.mode=0644; file-name\r\n"
   "modify=20120103123744;perm=adfrw;size=11;type=OS.unix=symlink;UNIX.group=0;UNIX.mode=0777; www\r\n",
   // facts in another order, and a device
   "type=dir; d\r\ntype=dir; e\r\nsize=1;type=file; a\r\nperm=el;type=dir; f\r\n"
      "type=OS.unix=chr-4/1;UNIX.mode=0600; console\r\n",
   // a symbolic link as RFC 3659 has it, with and without the target
   "type=dir; d\r\ntype=OS.unix=slink:/pub/a b;unique=1; l\r\ntype=OS.unix=slink;unique=2; m\r\n",
   // the total of `ls' in other languages, which may not be ASCII
   "insgesamt 12\r\n-rw-r--r--   1 lav root 1 Feb  2  2020 a\r\n",
   "insgesamt 4,0K\r\n-rw-r--r--   1 lav root 1 Feb  2  2020 a\r\n",
   "\xd0\xb8\xd1\x82\xd0\xbe\xd0\xb3\xd0\xbe 8\r\n-rw-r--r--   1 lav root 1 Feb  2  2020 a\r\n",
   "\xe7\x94\xa8\xe9\x87\x8f 0\r\n",
   0
};

#define UNIX_LINE "-rw-r--r--   1 lav root 1 Feb  2  2020 real\r\n"
#define LINK_LINE "lrwxrwxrwx   1 lav root 3 Feb  2  2020 x -> ../y\r\n"
#define DOS_LINE "07-13-98  09:06PM       <DIR>          x\r\n"
#define DOS_LINES DOS_LINE DOS_LINE DOS_LINE DOS_LINE DOS_LINE DOS_LINE
#define FORGED_UNIX "drwxr-xr-x   2 lav root 1 Feb  2  2020 x\r\n"
#define FORGED_UNIXES FORGED_UNIX FORGED_UNIX FORGED_UNIX FORGED_UNIX FORGED_UNIX FORGED_UNIX

static const char *const rejected[] = {
   // one line which is not understood
   UNIX_LINE "junk\r\n",
   "sh: ls: not found\r\n" UNIX_LINE,
   "total 5 files\r\n" UNIX_LINE,
   "insgesamt=12\r\n" UNIX_LINE,
   "size 12;\r\n" UNIX_LINE,
   "x1 12\r\n" UNIX_LINE,
   "junk 12b4\r\n" UNIX_LINE,
   // the last line has no end: it is not read
   UNIX_LINE "-rw-r--r--   1 lav root 1 Feb  2  2020 cut",
   UNIX_LINE "lrwxrwxrwx",
   UNIX_LINE "lrwxrwxrwx   1",
   "-rw-r--r--   1 lav root 1 Feb  2  2020 cut",
   // a target which holds "; " cannot be told from the name
   "type=dir; d\r\ntype=dir; e\r\ntype=OS.unix=slink:a; b;unique=1; l\r\n",
   // a piece of a target which reads as a fact of its own
   "type=dir; d\r\ntype=dir; e\r\ntype=OS.unix=slink:;type=dir;unique=1; l\r\n",
   "type=dir; d\r\ntype=dir; e\r\ntype=OS.unix=slink:a;type=dir;unique=1; l\r\n",
   "type=dir; d\r\ntype=dir; e\r\ntype=OS.unix=slink:;unique=1; l\r\n",
   // forged lines in the majority: the real ones are dropped
   UNIX_LINE DOS_LINES LINK_LINE,
   "type=file;size=1; real\r\n" DOS_LINES "type=OS.unix=symlink; x\r\n",
   // UNIX lines over MLSD: a line which starts like a special file is dropped
   // without an error of the parser
   "size=1;type=file; real\r\n" FORGED_UNIXES "perm=r;type=OS.unix=symlink; x\r\n",
   // MLSD lines over LIST: a real line can be read as one, under another name
   "type=dir; a;type=file; z\r\ntype=dir; b\r\ntype=dir; c\r\ntype=dir; d\r\n"
      "lrwxrwxrwx   1 lav root 3 Feb  2  2020 a;type=file; z -> ..\r\n",
   "type=dir; a\r\ntype=dir; b\r\ntype=dir; c\r\ntype=dir; d\r\n"
      "lrwxrwxrwx   1 lav root 3 Feb  2  2020 l;type=file; z -> /x\r\n",
   0
};

static bool check_listing(const FileAccess *ftp, const char *text, bool marked)
{
   int err = 0;
   FileSet *set = ftp->ParseLongList(text, strlen(text), &err);
   const bool ok = set != 0 && set->HasRejectedLines() == marked;
   if(!ok) {
      fprintf(stderr, "FAIL: %s, should %sbe marked:\n%s\n", set ? "set" : "no set", marked ? "" : "not ", text);
      failures++;
   }
   delete set;
   return ok;
}

#define CHECK(cond) \
   do { \
      if(!(cond)) { \
         fprintf(stderr, "FAIL: line %d: %s\n", __LINE__, #cond); \
         failures++; \
      } \
   } while(0)

int main(int, char **argv)
{
   private_home(argv);
   FileAccess *ftp = FileAccess::New("ftp");
   if(!ftp) {
      fprintf(stderr, "ftp=NULL\n");
      return 1;
   }
   for(int i = 0; honest_unix[i]; i++)
      check_listing(ftp, honest_unix[i], false);
   for(int i = 0; honest_other[i]; i++)
      check_listing(ftp, honest_other[i], false);
   for(int i = 0; rejected[i]; i++)
      check_listing(ftp, rejected[i], true);

   // the RFC 3659 form of a link is a link, with its target
   const char *slink="type=OS.unix=slink:/pub/a b;unique=1; l\r\ntype=OS.unix=slink; m\r\n";
   int slink_err=0;
   FileSet *links=ftp->ParseLongList(slink, strlen(slink), &slink_err);
   CHECK(links && slink_err == 0 && links->count() == 2);
   if(links && links->count() == 2) {
      const FileInfo *l = links->FindByName("l");
      const FileInfo *m = links->FindByName("m");
      CHECK(l && l->TypeIs(l->SYMLINK) && l->Has(l->SYMLINK_DEF) && !strcmp(l->symlink, "/pub/a b"));
      CHECK(m && m->TypeIs(m->SYMLINK) && !m->Has(m->SYMLINK_DEF));
   }
   delete links;

   // no line is understood, and no parser is chosen
   xstring junk;
   junk.set("");
   for(int i = 0; i < 20; i++)
      junk.append("junk\r\n");
   int err = 0;
   CHECK(ftp->ParseLongList(junk, junk.length(), &err) == 0);

   // copies and merges keep the mark, also of a set without entries
   FileSet marked, plain, empty;
   marked.SetRejectedLines();
   plain.Add(new FileInfo("a"));
   CHECK(!plain.HasRejectedLines());
   FileSet copy(&marked);
   CHECK(copy.HasRejectedLines());
   plain.Merge(&marked);
   CHECK(plain.HasRejectedLines());
   empty.Merge_insert(&marked);
   CHECK(empty.HasRejectedLines());
   empty.Empty();
   CHECK(!empty.HasRejectedLines());

   SMTask::Delete(ftp);
   SMTask::CollectGarbage();
   return failures ? 1 : 0;
}
