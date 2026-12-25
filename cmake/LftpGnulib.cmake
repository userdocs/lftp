# The gnulib subset: 18 files compiled from the installed gnulib package
# against the system headers, plus a shim header (gnulib-compat.h).
#
# Defines the object target `lftp_gnulib`. Only the headers listed below are
# copied into the build tree and put on the include path. The gnulib `lib/`
# directory itself must never be on an include path: it holds a `regex.h`
# that would hide the system one (and, after a bootstrap, replacement system
# headers).
set(lftp_gnulib_c_files
  argmatch exitfail filemode gettime human localcharset mbswidth md5
  memcasecmp modechange passfd quotearg sha1 time_rz xalloc-die xmalloc
  xstrtoumax)
set(lftp_gnulib_y_files parse-datetime)
# Headers that lftp sources or the files above include through <...> or from
# a different directory, with the headers those include in turn.
set(lftp_gnulib_headers
  arg-nonnull.h argmatch.h c-ctype.h filemode.h gettext.h human.h idx.h
  intprops-internal.h intprops.h localcharset.h mbswidth.h md5.h
  memcasecmp.h modechange.h parse-datetime.h passfd.h quote.h quotearg.h
  setlocale_null.h sha1.h sockets.h timespec.h xstrtol.h)

set(lftp_gnulib_missing "")
foreach(name IN LISTS lftp_gnulib_c_files)
  if(NOT EXISTS "${LFTP_GNULIB_DIR}/lib/${name}.c")
    list(APPEND lftp_gnulib_missing "lib/${name}.c")
  endif()
endforeach()
foreach(name IN LISTS lftp_gnulib_y_files)
  if(NOT EXISTS "${LFTP_GNULIB_DIR}/lib/${name}.y")
    list(APPEND lftp_gnulib_missing "lib/${name}.y")
  endif()
endforeach()
foreach(name IN LISTS lftp_gnulib_headers)
  if(NOT EXISTS "${LFTP_GNULIB_DIR}/lib/${name}")
    list(APPEND lftp_gnulib_missing "lib/${name}")
  endif()
endforeach()
if(lftp_gnulib_missing)
  string(REPLACE ";" ", " lftp_gnulib_missing_text "${lftp_gnulib_missing}")
  message(FATAL_ERROR
    "gnulib file(s) not found: ${lftp_gnulib_missing_text}\n"
    "LFTP_GNULIB_DIR is '${LFTP_GNULIB_DIR}'. Set LFTP_GNULIB_DIR to the "
    "directory that contains gnulib's lib/ (Ubuntu: apt install gnulib, "
    "default /usr/share/gnulib; Alpine has no gnulib package: copy that "
    "directory from Ubuntu's, as tools/dev/Dockerfile.alpine does). The "
    "version must provide the files above.")
endif()

find_package(BISON REQUIRED)

set(LFTP_GNULIB_INCLUDE_DIR "${CMAKE_BINARY_DIR}/gnulib-include")
foreach(name IN LISTS lftp_gnulib_headers)
  configure_file("${LFTP_GNULIB_DIR}/lib/${name}"
                 "${LFTP_GNULIB_INCLUDE_DIR}/${name}" COPYONLY)
endforeach()

# Some of the files include <error.h>, which musl does not have.
include(CheckIncludeFiles)
check_include_files(error.h lftp_have_error_h LANGUAGE C)
if(NOT lftp_have_error_h)
  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/gnulib-error.h"
                 "${LFTP_GNULIB_INCLUDE_DIR}/error.h" COPYONLY)
endif()

# Plain bison, not BISON_TARGET: that one also writes a parse-datetime.h that
# would hide gnulib's header of the same name.
set(lftp_gnulib_parse_datetime_c "${CMAKE_BINARY_DIR}/gnulib/parse-datetime.c")
add_custom_command(
  OUTPUT "${lftp_gnulib_parse_datetime_c}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/gnulib"
  COMMAND "${BISON_EXECUTABLE}" -o "${lftp_gnulib_parse_datetime_c}"
          "${LFTP_GNULIB_DIR}/lib/parse-datetime.y"
  DEPENDS "${LFTP_GNULIB_DIR}/lib/parse-datetime.y"
  COMMENT "Generating parse-datetime.c with bison"
  VERBATIM)

set(lftp_gnulib_sources "${lftp_gnulib_parse_datetime_c}")
foreach(name IN LISTS lftp_gnulib_c_files)
  list(APPEND lftp_gnulib_sources "${LFTP_GNULIB_DIR}/lib/${name}.c")
endforeach()

add_library(lftp_gnulib OBJECT ${lftp_gnulib_sources})
target_compile_definitions(lftp_gnulib PRIVATE IN_LIBGNU)
set_target_properties(lftp_gnulib PROPERTIES POSITION_INDEPENDENT_CODE ON)
# Third-party code: no warnings (the tarball's own build is not -Werror clean
# under every compiler either).
target_compile_options(lftp_gnulib PRIVATE -w)
# Include paths, HAVE_CONFIG_H and the forced shim come from lftp_config.
target_link_libraries(lftp_gnulib PUBLIC lftp_config)
