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

/* Shim for the CMake build, force-included (-include) before every source
   file. The Autotools build gets these definitions from gnulib's replacement
   headers; the CMake build uses the system headers and declares here exactly
   what they lack. */

#ifndef LFTP_GNULIB_COMPAT_H
#define LFTP_GNULIB_COMPAT_H

#include <config.h>
#include <sys/types.h>
#include <sys/stat.h>

#ifndef S_IRWXUGO
# define S_IRWXUGO (S_IRWXU | S_IRWXG | S_IRWXO)
#endif

/* File types that Linux C libraries do not have. */
#define S_ISCTG(m) 0
#define S_ISDOOR(m) 0
#define S_ISMPB(m) 0
#define S_ISMPC(m) 0
#define S_ISMPX(m) 0
#define S_ISNWK(m) 0
#define S_ISPORT(m) 0
#define S_ISWHT(m) 0
#define S_ISOFD(m) 0
#define S_ISOFL(m) 0
#ifndef S_TYPEISTMO   /* musl has it */
# define S_TYPEISTMO(p) 0
#endif

/* The helper macros that gnulib's own config.h defines (gnulib-common.m4 and
   extern-inline.m4 write them into it). gcc and clang only: this build is
   limited to Linux. The headers copied from gnulib (timespec.h,
   parse-datetime.h) use them, so they are needed in lftp sources as well. */
#define _GL_GNUC_PREREQ(major, minor) \
  ((__GNUC__ << 16) + __GNUC_MINOR__ >= ((major) << 16) + (minor))
#define _GL_CMP(n1, n2) (((n1) > (n2)) - ((n1) < (n2)))
#define _GL_ATTRIBUTE_ALLOC_SIZE(args) __attribute__ ((__alloc_size__ args))
#define _GL_ATTRIBUTE_COLD __attribute__ ((__cold__))
#define _GL_ATTRIBUTE_CONST __attribute__ ((__const__))
#define _GL_ATTRIBUTE_DEALLOC(f, i)
#define _GL_ATTRIBUTE_DEALLOC_FREE
#define _GL_ATTRIBUTE_FALLTHROUGH __attribute__ ((__fallthrough__))
#define _GL_ATTRIBUTE_FORMAT(spec) __attribute__ ((__format__ spec))
#define _GL_ATTRIBUTE_MALLOC __attribute__ ((__malloc__))
#define _GL_ATTRIBUTE_PURE __attribute__ ((__pure__))
#define _GL_ATTRIBUTE_RETURNS_NONNULL __attribute__ ((__returns_nonnull__))
#define _GL_UNUSED __attribute__ ((__unused__))
#define _GL_INLINE static inline
#define _GL_EXTERN_INLINE static inline
#define _GL_INLINE_HEADER_BEGIN
#define _GL_INLINE_HEADER_END

/* gnulib's time_rz.c and parse-datetime.y use this type. */
typedef struct tm_zone *timezone_t;

#ifdef IN_LIBGNU

/* static_assert and alignof are macros of <assert.h> and <stdalign.h> in C before C23, which clang uses. */
#include <assert.h>
#include <stdalign.h>
#include <string.h>
#include <time.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <wchar.h>
#include <wctype.h>
#include <uchar.h>
#include "setlocale_null.h"

static inline bool streq (const char *a, const char *b)
{ return strcmp (a, b) == 0; }
static inline bool memeq (const void *a, const void *b, size_t n)
{ return memcmp (a, b, n) == 0; }
static inline void mbszero (mbstate_t *state)
{ memset (state, 0, sizeof *state); }

/* The system C library does not provide these; wchar_t is 32 bits wide. */
#define c32width(c) wcwidth ((wchar_t) (c))
#define c32isprint(c) iswprint ((wint_t) (c))
#define c32iscntrl(c) iswcntrl ((wint_t) (c))

/* Provided by gnulib's time_rz.c. */
timezone_t tzalloc (const char *);
void tzfree (timezone_t);
struct tm *localtime_rz (timezone_t, time_t const *, struct tm *);
time_t mktime_z (timezone_t, struct tm *);

#endif /* IN_LIBGNU */

#endif /* LFTP_GNULIB_COMPAT_H */
