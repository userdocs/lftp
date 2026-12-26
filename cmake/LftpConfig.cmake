# Probes for config.h and the library dependencies.
#
# Produces <build>/config.h and <build>/configmake.h, and these targets:
#   lftp_config     include paths, HAVE_CONFIG_H, the forced shim header and
#                   the compile flags every lftp target shares
#   lftp_syslibs    libraries the system functions need (resolv, util, dl, intl)
#   lftp_terminfo   the terminfo/termcap library
#   lftp_readline, lftp_zlib, lftp_tls, lftp_expat, lftp_idn2
include(CheckIncludeFiles)
include(CheckSymbolExists)
include(CheckFunctionExists)
include(CheckLibraryExists)
include(CheckStructHasMember)
include(CheckCSourceCompiles)
include(CheckCSourceRuns)
include(FindPkgConfig)
include(GNUInstallDirs)

# The same feature-test environment Autotools uses (AC_USE_SYSTEM_EXTENSIONS,
# AC_SYS_LARGEFILE).
set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64)

# Rebuild when the shared trailer text changes.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${CMAKE_CURRENT_SOURCE_DIR}/configure.ac")

# ---- helpers ---------------------------------------------------------------
set(lftp_syslib_list "")

# lftp_check_headers(<var> <header>...): defines <var> when the headers
# compile together (a header is tested with the ones before it as a prelude).
macro(lftp_check_headers var)
  check_include_files("${ARGN}" ${var} LANGUAGE C)
endmacro()

# lftp_check_function(<name> [<var>]): link test, like AC_CHECK_FUNCS. The
# libraries found by lftp_search_lib() are linked.
macro(lftp_check_function name)
  string(TOUPPER "${name}" lftp_upper)
  set(CMAKE_REQUIRED_LIBRARIES ${lftp_syslib_list})
  check_function_exists(${name} HAVE_${lftp_upper})
  set(CMAKE_REQUIRED_LIBRARIES)
endmacro()

# lftp_search_lib(<function> <var> <lib>...): like AC_SEARCH_LIBS. Sets <var>
# when the function is in libc or in one of the libraries (which is then
# remembered for linking).
macro(lftp_search_lib function var)
  set(lftp_search_found "")
  set(CMAKE_REQUIRED_LIBRARIES ${lftp_syslib_list})
  check_function_exists(${function} lftp_cv_${function}_in_libc)
  set(CMAKE_REQUIRED_LIBRARIES)
  if(lftp_cv_${function}_in_libc)
    set(lftp_search_found TRUE)
  else()
    foreach(lftp_lib ${ARGN})
      check_library_exists(${lftp_lib} ${function} "" lftp_cv_${function}_in_${lftp_lib})
      if(lftp_cv_${function}_in_${lftp_lib})
        list(APPEND lftp_syslib_list ${lftp_lib})
        set(lftp_search_found TRUE)
        break()
      endif()
    endforeach()
  endif()
  set(${var} ${lftp_search_found})
endmacro()

# lftp_check_decl(<var> <symbol> <header>...): AC_CHECK_DECLS. <var> is set to
# 1 or 0.
macro(lftp_check_decl var symbol)
  check_symbol_exists(${symbol} "${ARGN}" lftp_cv_decl_${var})
  if(lftp_cv_decl_${var})
    set(${var} 1)
  else()
    set(${var} 0)
  endif()
endmacro()

# ---- options ---------------------------------------------------------------
if(LFTP_WITH_API)
  set(WITH_API 1)
endif()
if(LFTP_WITH_MODULES)
  set(WITH_MODULES 1)
endif()
if(NOT LFTP_ENABLE_IPV6)
  set(DISABLE_IPV6 1)
endif()
if(LFTP_ENABLE_NLS)
  set(ENABLE_NLS 1)
endif()

# ---- headers ---------------------------------------------------------------
lftp_check_headers(HAVE_ARPA_NAMESER_H sys/types.h arpa/nameser.h)
lftp_check_headers(HAVE_CURSES_H curses.h)
lftp_check_headers(HAVE_DLFCN_H dlfcn.h)
lftp_check_headers(HAVE_FCNTL_H fcntl.h)
lftp_check_headers(HAVE_IFADDRS_H sys/types.h sys/socket.h ifaddrs.h)
lftp_check_headers(HAVE_LANGINFO_H langinfo.h)
lftp_check_headers(HAVE_MEMORY_H memory.h)
lftp_check_headers(HAVE_NCURSES_CURSES_H ncurses/curses.h)
lftp_check_headers(HAVE_NCURSES_TERM_H ncurses/term.h)
lftp_check_headers(HAVE_NETINET_IN_SYSTM_H sys/types.h netinet/in.h netinet/in_systm.h)
lftp_check_headers(HAVE_NETINET_IP_H sys/types.h netinet/in.h netinet/in_systm.h netinet/ip.h)
lftp_check_headers(HAVE_NETINET_TCP_H sys/types.h netinet/in.h netinet/tcp.h)
lftp_check_headers(HAVE_PTY_H pty.h)
if(HAVE_ARPA_NAMESER_H)
  lftp_check_headers(HAVE_RESOLV_H sys/types.h netinet/in.h arpa/nameser.h resolv.h)
else()
  lftp_check_headers(HAVE_RESOLV_H sys/types.h netinet/in.h resolv.h)
endif()
lftp_check_headers(HAVE_STRING_H string.h)
lftp_check_headers(HAVE_SYS_IOCTL_H sys/ioctl.h)
lftp_check_headers(HAVE_SYS_SOCKET_H sys/types.h sys/socket.h)
lftp_check_headers(HAVE_SYS_STATFS_H sys/statfs.h)
lftp_check_headers(HAVE_SYS_STROPTS_H sys/stropts.h)
lftp_check_headers(HAVE_TERMCAP_H termcap.h)
lftp_check_headers(HAVE_TERMIOS_H termios.h)
lftp_check_headers(HAVE_TERMIO_H termio.h)
lftp_check_headers(HAVE_TERM_H term.h)
lftp_check_headers(HAVE_UNISTD_H unistd.h)
lftp_check_headers(HAVE_UTIL_H util.h)
lftp_check_headers(HAVE_WS2TCPIP_H ws2tcpip.h)

# ---- libraries searched by symbol -----------------------------------------
lftp_search_lib(dlopen lftp_found_dlopen dl)
if(lftp_found_dlopen)
  set(HAVE_DLOPEN 1)
endif()
lftp_search_lib(res_search lftp_found_res_search resolv bind)
if(lftp_found_res_search)
  set(HAVE_RES_SEARCH 1)
endif()
lftp_search_lib(hstrerror lftp_found_hstrerror resolv)
lftp_search_lib(openpty lftp_found_openpty util)
if(lftp_found_openpty)
  set(HAVE_OPENPTY 1)
endif()

# Terminal capabilities (lftp_TERMINFO): prefer a library with tigetstr.
set(lftp_terminfo_lib "")
check_function_exists(tigetstr lftp_cv_tigetstr_in_libc)
if(lftp_cv_tigetstr_in_libc)
  set(HAVE_TIGETSTR 1)
else()
  foreach(lftp_lib tinfo curses ncurses)
    check_library_exists(${lftp_lib} tigetstr "" lftp_cv_tigetstr_in_${lftp_lib})
    if(lftp_cv_tigetstr_in_${lftp_lib})
      set(lftp_terminfo_lib ${lftp_lib})
      set(HAVE_TIGETSTR 1)
      break()
    endif()
  endforeach()
endif()
if(HAVE_TIGETSTR)
  set(CMAKE_REQUIRED_LIBRARIES ${lftp_terminfo_lib})
  check_function_exists(tgetstr HAVE_TGETSTR)
  set(CMAKE_REQUIRED_LIBRARIES)
else()
  check_library_exists(termcap tgetstr "" lftp_cv_tgetstr_in_termcap)
  if(NOT lftp_cv_tgetstr_in_termcap)
    message(FATAL_ERROR "No terminfo, termcap or curses library found. "
            "Install ncurses-devel.")
  endif()
  set(lftp_terminfo_lib termcap)
  set(HAVE_TGETSTR 1)
endif()
if(NOT (HAVE_CURSES_H OR HAVE_NCURSES_CURSES_H OR HAVE_TERM_H OR
        HAVE_NCURSES_TERM_H OR HAVE_TERMCAP_H))
  message(FATAL_ERROR "No terminfo, termcap or curses headers found. "
          "Install ncurses-devel.")
endif()

# ---- functions -------------------------------------------------------------
foreach(lftp_fn
    fallocate fchdir getaddrinfo gethostbyname2 getipnodebyname getnameinfo
    gettimeofday lchown random recvmsg sendmsg setpgid setsid statfs
    tcgetattr tzalloc _getpty)
  lftp_check_function(${lftp_fn})
endforeach()
lftp_check_function(dn_expand)

check_symbol_exists(clock_gettime time.h HAVE_CLOCK_GETTIME)
check_symbol_exists(timespec_get time.h HAVE_TIMESPEC_GET)
check_symbol_exists(CODESET langinfo.h HAVE_LANGINFO_CODESET)

# iconv is in the C library. ICONV_CONST is `const` when iconv() takes const char **.
check_function_exists(iconv_open HAVE_ICONV)
check_c_source_compiles("
#include <stddef.h>
#include <iconv.h>
extern size_t iconv (iconv_t cd, char **inbuf, size_t *inbytesleft,
                     char **outbuf, size_t *outbytesleft);
int main (void) { return 0; }" lftp_iconv_takes_char_pp)
if(lftp_iconv_takes_char_pp)
  set(LFTP_ICONV_CONST "")
else()
  set(LFTP_ICONV_CONST "const")
endif()

# ---- declarations ----------------------------------------------------------
set(lftp_decl_headers sys/types.h sys/socket.h stdio.h stdlib.h time.h string.h
    netinet/in.h arpa/inet.h)
if(HAVE_ARPA_NAMESER_H)
  list(APPEND lftp_decl_headers arpa/nameser.h)
endif()
if(HAVE_RESOLV_H)
  list(APPEND lftp_decl_headers resolv.h)
endif()
lftp_check_decl(HAVE_DECL_DN_EXPAND dn_expand ${lftp_decl_headers})
lftp_check_decl(HAVE_DECL_SNPRINTF snprintf ${lftp_decl_headers})
lftp_check_decl(HAVE_DECL_STRPTIME strptime ${lftp_decl_headers})
lftp_check_decl(HAVE_DECL_VSNPRINTF vsnprintf ${lftp_decl_headers})
lftp_check_decl(HAVE_DECL_RES_SEARCH res_search
                stdio.h sys/types.h netinet/in.h arpa/nameser.h resolv.h)
lftp_check_decl(HAVE_DECL_HSTRERROR hstrerror netdb.h)
lftp_check_decl(HAVE_DECL_H_ERRNO h_errno netdb.h)
lftp_check_decl(HAVE_DECL_STRMODE strmode string.h stdlib.h unistd.h)
lftp_check_decl(HAVE_DECL_MBSWIDTH_IN_WCHAR_H mbswidth wchar.h)

check_c_source_compiles("
#include <netdb.h>
int main (void) {
#ifndef h_errno
  extern int h_errno;
#endif
  int iu_x = h_errno; return iu_x; }" HAVE_H_ERRNO)

# ---- types, structures, language features ---------------------------------
check_struct_has_member("struct sockaddr" sa_len "sys/types.h;sys/socket.h"
                        HAVE_STRUCT_SOCKADDR_SA_LEN LANGUAGE C)
check_struct_has_member("struct sockaddr_in6" sin6_scope_id
                        "sys/types.h;sys/socket.h;netinet/in.h"
                        HAVE_STRUCT_SOCKADDR_IN6_SIN6_SCOPE_ID LANGUAGE C)
check_struct_has_member("struct tm" tm_gmtoff "time.h" HAVE_STRUCT_TM_TM_GMTOFF LANGUAGE C)
check_struct_has_member("struct tm" tm_zone "time.h" HAVE_STRUCT_TM_TM_ZONE LANGUAGE C)
# Nanoseconds of file times, under the names gnulib's stat-time.m4 gives them.
check_struct_has_member("struct stat" st_atim.tv_nsec "sys/types.h;sys/stat.h"
                        HAVE_STRUCT_STAT_ST_ATIM_TV_NSEC LANGUAGE C)
check_struct_has_member("struct stat" st_atimespec.tv_nsec "sys/types.h;sys/stat.h"
                        HAVE_STRUCT_STAT_ST_ATIMESPEC_TV_NSEC LANGUAGE C)
check_struct_has_member("struct msghdr" msg_accrights
                        "sys/types.h;sys/socket.h;sys/uio.h"
                        HAVE_STRUCT_MSGHDR_MSG_ACCRIGHTS LANGUAGE C)
check_c_source_compiles("
#include <sys/types.h>
#include <time.h>
int main (void) { struct tm t; t.tm_sec = 0; return t.tm_sec; }" lftp_tm_in_time_h)
if(NOT lftp_tm_in_time_h)
  set(TM_IN_SYS_TIME 1)
endif()
check_c_source_compiles("
struct s { int a, b; };
int main (void) { struct s *p = &(struct s) { 1, 2 }; return p->a - 1; }"
  HAVE_COMPOUND_LITERALS)
check_c_source_compiles("
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
int main (void) {
  int x = AF_INET6; struct in6_addr y; struct sockaddr_in6 z;
  return (&x && &y && &z) ? 0 : 1; }" HAVE_IPV6)

# ---- run tests -------------------------------------------------------------
check_c_source_runs("
#include <stdarg.h>
#include <stdlib.h>
void f (int i, ...) {
  va_list args1, args2;
  va_start (args1, i);
  va_copy (args2, args1);
  if (va_arg (args2, int) != 42 || va_arg (args1, int) != 42) exit (1);
  va_end (args1); va_end (args2);
}
int main (void) { f (0, 42); return 0; }" lftp_cv_va_copy)
if(lftp_cv_va_copy)
  set(LFTP_VA_COPY va_copy)
else()
  check_c_source_runs("
#include <stdarg.h>
#include <stdlib.h>
void f (int i, ...) {
  va_list args1, args2;
  va_start (args1, i);
  __va_copy (args2, args1);
  if (va_arg (args2, int) != 42 || va_arg (args1, int) != 42) exit (1);
  va_end (args1); va_end (args2);
}
int main (void) { f (0, 42); return 0; }" lftp_cv___va_copy)
  if(NOT lftp_cv___va_copy)
    message(FATAL_ERROR "Can't find a way to va_copy.")
  endif()
  set(LFTP_VA_COPY __va_copy)
endif()

# Old glibc versions have a broken posix_fallocate().
check_c_source_runs("
#define _XOPEN_SOURCE 600
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
int main (void) {
  int fd = creat (\"conftest.temp\", 0600);
  int ret;
  if (fd == -1) { perror (\"creat()\"); return 2; }
  ret = posix_fallocate (fd, 1024, 1024) < 0 ? 1 : 0;
  unlink (\"conftest.temp\");
  return ret; }" HAVE_POSIX_FALLOCATE)

check_c_source_compiles("
#define _XOPEN_SOURCE 600
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
int main (void) {
  int res = posix_fadvise ((int) 0, (off_t) 0, (off_t) 0, POSIX_FADV_NORMAL);
  int a = POSIX_FADV_SEQUENTIAL; int b = POSIX_FADV_NOREUSE;
  int c = POSIX_FADV_RANDOM; int d = POSIX_FADV_WILLNEED;
  int e = POSIX_FADV_DONTNEED;
  return res + a + b + c + d + e; }" HAVE_POSIX_FADVISE)

# gnulib's time_rz.m4: localtime() must not loop forever on extreme times.
# The program sets TZ itself, as gnulib's test does from the shell.
check_c_source_runs("
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
int main (void) {
  time_t t = -67768038400666600;
  struct tm *tm;
  setenv (\"TZ\", \"QQQ0\", 1);
  alarm (2);
  tm = localtime (&t);
  return tm && tm->tm_isdst;
}" lftp_cv_localtime_works)
if(NOT lftp_cv_localtime_works)
  set(HAVE_LOCALTIME_INFLOOP_BUG 1)
endif()

# ---- libraries -------------------------------------------------------------
find_package(PkgConfig REQUIRED)

pkg_check_modules(LFTP_READLINE readline>=5.0 IMPORTED_TARGET)
if(NOT LFTP_READLINE_FOUND)
  message(FATAL_ERROR "cannot find the readline library (version 5.0 or "
          "later), install the readline development package")
endif()

# gettext() is in glibc. musl has a small one of its own, but where GNU
# gettext's libintl.h is installed, that header needs libintl.
find_package(Intl)
if(Intl_FOUND AND Intl_LIBRARIES)
  list(APPEND lftp_syslib_list ${Intl_LIBRARIES})
elseif(LFTP_ENABLE_NLS AND NOT Intl_FOUND)
  message(FATAL_ERROR "gettext() was not found. Install the gettext "
          "development package, or configure with -DLFTP_ENABLE_NLS=OFF.")
endif()

find_package(ZLIB REQUIRED)

find_package(EXPAT)
if(EXPAT_FOUND)
  set(HAVE_EXPAT_H 1)
  set(HAVE_LIBEXPAT 1)
endif()

pkg_check_modules(LFTP_IDN2 libidn2 IMPORTED_TARGET)
if(LFTP_IDN2_FOUND)
  set(LIBIDN2 1)
else()
  message(WARNING "Libidn2 not found: building without IDN2 support")
endif()

if(LFTP_TLS STREQUAL "gnutls")
  pkg_check_modules(LFTP_GNUTLS gnutls>=1.0.0 IMPORTED_TARGET)
  if(NOT LFTP_GNUTLS_FOUND)
    message(FATAL_ERROR "LFTP_TLS=gnutls but GnuTLS (>= 1.0.0) was not found. "
            "Install it, or use -DLFTP_TLS=openssl or -DLFTP_TLS=none.")
  endif()
  set(USE_GNUTLS 1)
  # 0xMMmmpp, as `printf "0x%02X%02X%02X"` in configure.ac.
  string(REPLACE "." ";" lftp_gnutls_parts "${LFTP_GNUTLS_VERSION}")
  set(lftp_hex_digits 0 1 2 3 4 5 6 7 8 9 A B C D E F)
  set(LFTP_LIBGNUTLS_VERSION_CODE "0x")
  foreach(lftp_idx 0 1 2)
    list(GET lftp_gnutls_parts ${lftp_idx} lftp_part)
    string(REGEX REPLACE "[^0-9].*$" "" lftp_part "${lftp_part}")
    math(EXPR lftp_hi "${lftp_part} / 16")
    math(EXPR lftp_lo "${lftp_part} % 16")
    list(GET lftp_hex_digits ${lftp_hi} lftp_hi_digit)
    list(GET lftp_hex_digits ${lftp_lo} lftp_lo_digit)
    string(APPEND LFTP_LIBGNUTLS_VERSION_CODE "${lftp_hi_digit}${lftp_lo_digit}")
  endforeach()
elseif(LFTP_TLS STREQUAL "openssl")
  find_package(OpenSSL REQUIRED)
  set(USE_OPENSSL 1)
endif()

# ---- shared trailer from configure.ac -------------------------------------
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/configure.ac" lftp_configure_ac)
string(FIND "${lftp_configure_ac}" "AH_BOTTOM([\n" lftp_bottom_start)
if(lftp_bottom_start EQUAL -1)
  message(FATAL_ERROR "The AH_BOTTOM([ ... ]) block was not found in "
          "configure.ac; cmake/LftpConfig.cmake reads the config.h trailer "
          "from it.")
endif()
math(EXPR lftp_bottom_start "${lftp_bottom_start} + 12")
string(SUBSTRING "${lftp_configure_ac}" ${lftp_bottom_start} -1 lftp_bottom_rest)
string(FIND "${lftp_bottom_rest}" "\n])\n" lftp_bottom_len)
if(lftp_bottom_len EQUAL -1)
  message(FATAL_ERROR "The end of the AH_BOTTOM block was not found in "
          "configure.ac.")
endif()
string(SUBSTRING "${lftp_bottom_rest}" 0 ${lftp_bottom_len} LFTP_CONFIG_BOTTOM)

configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/config.h.in"
               "${CMAKE_BINARY_DIR}/config.h" @ONLY)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/configmake.h.in"
               "${CMAKE_BINARY_DIR}/configmake.h" @ONLY)

# ---- targets ---------------------------------------------------------------
add_library(lftp_config INTERFACE)
target_include_directories(lftp_config INTERFACE
  "${CMAKE_BINARY_DIR}"
  "${LFTP_GNULIB_INCLUDE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/trio")
target_compile_definitions(lftp_config INTERFACE HAVE_CONFIG_H)
# Every lftp target, shared libraries and modules too, may call gettext().
if(Intl_LIBRARIES)
  target_link_libraries(lftp_config INTERFACE ${Intl_LIBRARIES})
endif()
target_compile_options(lftp_config INTERFACE
  "SHELL:-include ${CMAKE_CURRENT_SOURCE_DIR}/cmake/gnulib-compat.h"
  "$<$<COMPILE_LANGUAGE:C>:-Wall>"
  "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wwrite-strings;-Woverloaded-virtual;-fno-exceptions;-fno-rtti>")

add_library(lftp_syslibs INTERFACE)
foreach(lftp_lib ${lftp_syslib_list})
  target_link_libraries(lftp_syslibs INTERFACE ${lftp_lib})
endforeach()

add_library(lftp_terminfo INTERFACE)
if(lftp_terminfo_lib)
  target_link_libraries(lftp_terminfo INTERFACE ${lftp_terminfo_lib})
endif()

add_library(lftp_readline INTERFACE)
target_link_libraries(lftp_readline INTERFACE PkgConfig::LFTP_READLINE)

add_library(lftp_zlib INTERFACE)
target_link_libraries(lftp_zlib INTERFACE ZLIB::ZLIB)

add_library(lftp_tls INTERFACE)
if(USE_GNUTLS)
  target_link_libraries(lftp_tls INTERFACE PkgConfig::LFTP_GNUTLS)
elseif(USE_OPENSSL)
  target_link_libraries(lftp_tls INTERFACE OpenSSL::SSL OpenSSL::Crypto)
endif()

add_library(lftp_expat INTERFACE)
if(EXPAT_FOUND)
  target_link_libraries(lftp_expat INTERFACE EXPAT::EXPAT)
endif()

add_library(lftp_idn2 INTERFACE)
if(LFTP_IDN2_FOUND)
  target_link_libraries(lftp_idn2 INTERFACE PkgConfig::LFTP_IDN2)
endif()
