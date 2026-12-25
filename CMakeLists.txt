# CMake build for lftp and liblftp-api, next to the Autotools build.
# See docs/superpowers/specs/2026-12-19-lftp-cmake-build-design.md.
cmake_minimum_required(VERSION 3.28)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

project(lftp LANGUAGES C CXX)
include(LftpVersion)
lftp_read_version(LFTP_VERSION)
message(STATUS "lftp version: ${LFTP_VERSION}")

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "This CMake build supports Linux with glibc or musl only "
          "(found ${CMAKE_SYSTEM_NAME}). Use the Autotools build instead.")
endif()
# glibc is known by its macro. musl defines none, so without __GLIBC__ the
# compiler's target triplet must name musl.
include(CheckSymbolExists)
check_symbol_exists(__GLIBC__ features.h LFTP_HAVE_GLIBC)
if(NOT LFTP_HAVE_GLIBC)
  execute_process(COMMAND "${CMAKE_C_COMPILER}" -dumpmachine
                  OUTPUT_VARIABLE lftp_c_machine
                  OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(CMAKE_C_COMPILER_TARGET)
    set(lftp_c_machine "${CMAKE_C_COMPILER_TARGET}")
  endif()
  if(NOT lftp_c_machine MATCHES "musl")
    message(FATAL_ERROR "This CMake build supports the C libraries glibc and "
            "musl only (__GLIBC__ is not defined by <features.h>, and the "
            "compiler's target '${lftp_c_machine}' does not name musl). "
            "Use the Autotools build instead.")
  endif()
endif()

# ---- Options ---------------------------------------------------------------
option(LFTP_WITH_API "Build liblftp-api" ON)
option(LFTP_WITH_MODULES "Build modular lftp (protocols become shared modules)" OFF)
set(LFTP_TLS "gnutls" CACHE STRING "TLS library: gnutls, openssl or none")
set_property(CACHE LFTP_TLS PROPERTY STRINGS gnutls openssl none)
option(LFTP_ENABLE_IPV6 "Enable IPv6 code" ON)
option(LFTP_ENABLE_NLS "Enable translations" ON)
option(LFTP_BUILD_TESTS "Build the tests" ON)
set(LFTP_GNULIB_DIR "/usr/share/gnulib" CACHE PATH
    "Directory of the gnulib sources (contains lib/ and m4/)")
if(NOT LFTP_TLS MATCHES "^(gnutls|openssl|none)$")
  message(FATAL_ERROR "LFTP_TLS must be gnutls, openssl or none (got '${LFTP_TLS}')")
endif()

# ---- Build type and compiler flags ----------------------------------------
get_property(lftp_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT lftp_multi_config AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
# lftp's tests rely on assert(); nothing may compile it out. Two steps:
# - Strip -DNDEBUG from the build-type flags, so default builds never define it.
# - Add -UNDEBUG for a -DNDEBUG in the user's own CFLAGS/CXXFLAGS, which are
#   left unedited. Compile options follow CMAKE_<LANG>_FLAGS, so it wins. It
#   must come before anything that creates targets.
add_compile_options(-UNDEBUG)
foreach(lang C CXX)
  foreach(cfg RELEASE RELWITHDEBINFO MINSIZEREL)
    string(REGEX REPLACE "(^| )[-/]DNDEBUG( |$)" " "
           CMAKE_${lang}_FLAGS_${cfg} "${CMAKE_${lang}_FLAGS_${cfg}}")
    string(STRIP "${CMAKE_${lang}_FLAGS_${cfg}}" CMAKE_${lang}_FLAGS_${cfg})
  endforeach()
endforeach()

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# The gnulib check comes first so that a wrong LFTP_GNULIB_DIR fails at once.
include(LftpGnulib)
include(LftpConfig)

if(LFTP_BUILD_TESTS)
  enable_testing()
endif()

add_subdirectory(src)
if(LFTP_BUILD_TESTS)
  add_subdirectory(tests)
endif()
add_subdirectory(po)

# ---- Installation (the rest is in src/ and po/) ---------------------------
# lftp.conf is a user's file: install it only when it is absent, so a reinstall
# never overwrites an edited one. The check runs at install time, on the
# DESTDIR the user gives (and not at all relative to the build tree).
# lftp reads the SYSCONFDIR it was compiled with (CMAKE_INSTALL_FULL_SYSCONFDIR).
# GNUInstallDirs puts that outside the prefix for some prefixes (/usr gives
# /etc), so the file goes there. Otherwise it is <prefix>/<sysconfdir>, written
# as a run-time form so that `cmake --install --prefix` still relocates it.
if("${CMAKE_INSTALL_FULL_SYSCONFDIR}" STREQUAL "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_SYSCONFDIR}")
  set(lftp_conf_dir "\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_SYSCONFDIR}")
else()
  set(lftp_conf_dir "${CMAKE_INSTALL_FULL_SYSCONFDIR}")
endif()
install(CODE "
  set(lftp_conf_dir \"${lftp_conf_dir}\")
  if(EXISTS \"\$ENV{DESTDIR}\${lftp_conf_dir}/lftp.conf\")
    message(STATUS \"Keeping existing: \$ENV{DESTDIR}\${lftp_conf_dir}/lftp.conf\")
  else()
    # file(INSTALL) adds DESTDIR itself.
    file(INSTALL \"${CMAKE_CURRENT_SOURCE_DIR}/lftp.conf\"
         DESTINATION \"\${lftp_conf_dir}\"
         PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
  endif()
" COMPONENT config)
install(FILES doc/lftp.1 doc/lftpget.1 DESTINATION "${CMAKE_INSTALL_MANDIR}/man1")
install(FILES doc/lftp.conf.5 DESTINATION "${CMAKE_INSTALL_MANDIR}/man5")
install(FILES contrib/lftp.desktop DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
install(FILES contrib/lftp-icon.png
        DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/48x48/apps")
install(FILES contrib/_lftp DESTINATION "${CMAKE_INSTALL_DATADIR}/zsh/site-functions")

# ---- The package: find_package(lftp CONFIG) --------------------------------
# <libdir>/cmake/lftp holds the exported targets lftp::api, lftp::jobs and
# lftp::tasks, lftp-config.cmake and a version file. The version is the leading
# numeric part of LFTP_VERSION (0.0.0 if there is none).
include(CMakePackageConfigHelpers)
set(lftp_package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/lftp")
string(REGEX MATCH "^[0-9]+(\\.[0-9]+)*" lftp_package_version "${LFTP_VERSION}")
if(lftp_package_version STREQUAL "")
  set(lftp_package_version "0.0.0")
endif()
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/lftp-config.cmake.in"
               "${CMAKE_BINARY_DIR}/lftp-config.cmake" @ONLY)
write_basic_package_version_file("${CMAKE_BINARY_DIR}/lftp-config-version.cmake"
  VERSION "${lftp_package_version}" COMPATIBILITY SameMajorVersion)
install(EXPORT lftp-targets NAMESPACE lftp:: DESTINATION "${lftp_package_dir}")
install(FILES "${CMAKE_BINARY_DIR}/lftp-config.cmake"
              "${CMAKE_BINARY_DIR}/lftp-config-version.cmake"
        DESTINATION "${lftp_package_dir}")
