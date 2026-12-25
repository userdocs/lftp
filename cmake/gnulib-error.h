/*
 * lftp - file transfer program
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

/* <error.h> for C libraries that have none (musl). The CMake build copies it
   into its include directory only when the probe for the system header fails.
   It has the one function that the gnulib files in lftp_gnulib call. */

#ifndef LFTP_GNULIB_ERROR_H
#define LFTP_GNULIB_ERROR_H

#include <errno.h>   /* program_invocation_name, with _GNU_SOURCE */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* As in glibc: "program: message[: error text]" on stderr, after flushing
   stdout; a nonzero status ends the program with it. */
__attribute__ ((__format__ (__printf__, 3, 4)))
static inline void
error (int status, int errnum, const char *format, ...)
{
  va_list args;

  fflush (stdout);
  fprintf (stderr, "%s: ", program_invocation_name);
  va_start (args, format);
  vfprintf (stderr, format, args);
  va_end (args);
  if (errnum)
    fprintf (stderr, ": %s", strerror (errnum));
  putc ('\n', stderr);
  fflush (stderr);
  if (status)
    exit (status);
}

#endif /* LFTP_GNULIB_ERROR_H */
