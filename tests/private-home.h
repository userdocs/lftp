/*
 * lftp - file transfer program
 *
 * Copyright (c) 1996-2026 by Alexander V. Lukyanov (lav@yars.free.net)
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

// An LFTP_HOME of its own for a test program: tests run side by side must not
// share the bookmark file, nor write into the files of whoever runs them.
//
// Call private_home(argv) as the first statement of main().  lftp fixes the
// place of its files before main(), so the first call makes a directory and
// runs the program again with LFTP_HOME set to it.  The process removes the
// directory when it exits; its children inherit it and leave it alone.

#ifndef LFTP_TESTS_PRIVATE_HOME_H
#define LFTP_TESTS_PRIVATE_HOME_H

#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

// "<pid of the owner>:<directory>"
#define PRIVATE_HOME_MARKER "LFTP_TEST_HOME"

static inline void private_home_fail(const char *what)
{
   perror(what);
   (void)fprintf(stderr, "private-home: the test cannot have an LFTP_HOME of its own\n");
   exit(1);
}

static inline int private_home_remove_one(const char *path, const struct stat *, int, struct FTW *)
{
   if(remove(path) != 0)
      perror(path);
   return 0;
}

// Removes a directory and what is in it.
static inline void private_home_remove_tree(const char *dir)
{
   // FTW_PHYS: a link is removed, never followed
   if(nftw(dir, private_home_remove_one, 16, FTW_DEPTH | FTW_PHYS) != 0)
      perror(dir);
}

static inline void private_home_remove()
{
   const char *marker = getenv(PRIVATE_HOME_MARKER);
   if(!marker)
      return;
   char *end = 0;
   const long owner = strtol(marker, &end, 10);
   // a child made by fork() runs the handlers of its parent too
   if(*end != ':' || owner != static_cast<long>(getpid()))
      return;
   private_home_remove_tree(end + 1);
}

static inline void private_home(char **argv)
{
   if(getenv(PRIVATE_HOME_MARKER)) {
      if(atexit(private_home_remove) != 0)
         private_home_fail("atexit");
      return;
   }
   const char *tmp = getenv("TMPDIR");
   if(!tmp || !*tmp)
      tmp = "/tmp";
   char name[PATH_MAX];
   const int n = snprintf(name, sizeof(name), "%s/lftp-test-XXXXXX", tmp);
   if(n < 0 || n >= static_cast<int>(sizeof(name)) || !mkdtemp(name))
      private_home_fail("private-home: mkdtemp");
   // absolute, as tests change the current directory
   char *dir = realpath(name, 0);
   if(!dir)
      private_home_fail(name);
   char marker[PATH_MAX + 32];
   (void)snprintf(marker, sizeof(marker), "%ld:%s", static_cast<long>(getpid()), dir);
   if(setenv("LFTP_HOME", dir, 1) != 0 || setenv(PRIVATE_HOME_MARKER, marker, 1) != 0)
      private_home_fail("private-home: setenv");
   execvp(argv[0], argv);
   perror(argv[0]);
   (void)rmdir(dir);
   private_home_fail("private-home: exec");
}

#endif
