# Libraries (static, or shared with LFTP_WITH_MODULES), modules and the lftp program. The source lists live in sources.cmake
# under the names src/Makefile.am uses; tools/dev/compare-sources.sh keeps them
# equal.
include("${CMAKE_CURRENT_SOURCE_DIR}/sources.cmake")

# lftp_source_list(<out> <list>...): the compiled files of a Makefile.am list,
# without headers, as absolute paths.
function(lftp_source_list out)
  set(files "")
  foreach(list IN LISTS ARGN)
    foreach(file IN LISTS ${list})
      if(file MATCHES "\\.(c|cc)$")
        list(APPEND files "${CMAKE_CURRENT_SOURCE_DIR}/${file}")
      endif()
    endforeach()
  endforeach()
  set(${out} "${files}" PARENT_SCOPE)
endfunction()

# Every protocol and command module is an object library; the objects go into
# liblftp_tasks or liblftp_jobs as in Autotools.
function(lftp_object_library name)
  lftp_source_list(files ${ARGN})
  add_library(${name} OBJECT ${files})
  target_link_libraries(${name} PRIVATE
    lftp_config lftp_syslibs lftp_terminfo lftp_zlib lftp_tls lftp_expat lftp_idn2)
endfunction()

lftp_object_library(lftp_pty liblftp_pty_la_SOURCES)
lftp_object_library(lftp_network liblftp_network_la_SOURCES)
lftp_object_library(lftp_proto_ftp proto_ftp_la_SOURCES)
lftp_object_library(lftp_proto_http proto_http_la_SOURCES)
lftp_object_library(lftp_proto_file proto_file_la_SOURCES)
lftp_object_library(lftp_proto_fish proto_fish_la_SOURCES)
lftp_object_library(lftp_proto_sftp proto_sftp_la_SOURCES)
lftp_object_library(lftp_cmd_mirror cmd_mirror_la_SOURCES)
lftp_object_library(lftp_cmd_sleep cmd_sleep_la_SOURCES)
lftp_object_library(lftp_cmd_torrent cmd_torrent_la_SOURCES)

# CMake puts $<TARGET_OBJECTS:...> before ordinary sources in an archive. The
# order decides static initialisation (Timer's globals must exist before the
# objects that use them are destroyed), so the plain sources are an object
# library too, listed first, as libtool puts SOURCES before LIBADD.
lftp_object_library(lftp_tasks_core liblftp_tasks_la_SOURCES)
lftp_object_library(lftp_jobs_core liblftp_jobs_la_SOURCES)
# What a program must link besides the static libraries, as seen from an
# installed package: library names, imported targets and the commands that
# create those targets in lftp-config.cmake (lftp_package_deps, written to the
# parent scope for the package file). Shared libraries link their own
# dependencies, so this is empty with LFTP_WITH_MODULES.
set(lftp_install_items "")
set(lftp_package_deps "")
if(NOT LFTP_WITH_MODULES)
  foreach(lftp_lib IN LISTS lftp_syslib_list)
    list(APPEND lftp_install_items ${lftp_lib})
  endforeach()
  if(lftp_terminfo_lib)
    list(APPEND lftp_install_items ${lftp_terminfo_lib})
  endif()
  list(APPEND lftp_install_items ZLIB::ZLIB)
  string(APPEND lftp_package_deps "find_dependency(ZLIB)\n")
  if(USE_GNUTLS)
    list(APPEND lftp_install_items PkgConfig::LFTP_DEP_GNUTLS)
    string(APPEND lftp_package_deps "lftp_find_pkgconfig(LFTP_DEP_GNUTLS gnutls)\n")
  elseif(USE_OPENSSL)
    list(APPEND lftp_install_items OpenSSL::SSL OpenSSL::Crypto)
    string(APPEND lftp_package_deps "find_dependency(OpenSSL)\n")
  endif()
  if(EXPAT_FOUND)
    list(APPEND lftp_install_items EXPAT::EXPAT)
    string(APPEND lftp_package_deps "find_dependency(EXPAT)\n")
  endif()
  if(LFTP_IDN2_FOUND)
    list(APPEND lftp_install_items PkgConfig::LFTP_DEP_IDN2)
    string(APPEND lftp_package_deps "lftp_find_pkgconfig(LFTP_DEP_IDN2 libidn2)\n")
  endif()
endif()
set(LFTP_PACKAGE_DEPENDENCIES "${lftp_package_deps}" PARENT_SCOPE)

# lftp_static_private(<library> <target>...): link a static library privately
# to build-tree targets. They are not exported (they carry build and source
# paths); the installed package gets lftp_install_items instead.
function(lftp_static_private library)
  foreach(item IN LISTS ARGN)
    target_link_libraries(${library} PRIVATE "$<BUILD_INTERFACE:${item}>")
  endforeach()
  foreach(item IN LISTS lftp_install_items)
    target_link_libraries(${library} INTERFACE "$<INSTALL_INTERFACE:${item}>")
  endforeach()
endfunction()

if(NOT LFTP_WITH_MODULES)
add_library(liblftp_tasks STATIC
  $<TARGET_OBJECTS:lftp_tasks_core>
  $<TARGET_OBJECTS:lftp_pty>
  $<TARGET_OBJECTS:lftp_network>
  $<TARGET_OBJECTS:lftp_proto_ftp>
  $<TARGET_OBJECTS:lftp_proto_http>
  $<TARGET_OBJECTS:lftp_proto_file>
  $<TARGET_OBJECTS:lftp_proto_fish>
  $<TARGET_OBJECTS:lftp_proto_sftp>
  $<TARGET_OBJECTS:lftp_gnulib>)
set_target_properties(liblftp_tasks PROPERTIES OUTPUT_NAME lftp-tasks)
lftp_static_private(liblftp_tasks
  lftp_config lftp_syslibs lftp_terminfo lftp_zlib lftp_tls lftp_expat lftp_idn2)

add_library(liblftp_jobs STATIC
  $<TARGET_OBJECTS:lftp_jobs_core>
  $<TARGET_OBJECTS:lftp_cmd_mirror>
  $<TARGET_OBJECTS:lftp_cmd_sleep>
  $<TARGET_OBJECTS:lftp_cmd_torrent>)
set_target_properties(liblftp_jobs PROPERTIES OUTPUT_NAME lftp-jobs)
target_link_libraries(liblftp_jobs PUBLIC liblftp_tasks)
target_link_libraries(liblftp_jobs PRIVATE "$<BUILD_INTERFACE:lftp_config>")
else()
# Modular build: the libraries are shared (libtool 0:0:0, like Autotools) and
# every protocol and command is a module that lftp loads with dlopen. The core
# objects come first in liblftp-tasks and -jobs, as in the static archives
# (static initialisation order). gnulib lives in liblftp-tasks as a whole, so
# every module can use it.
add_library(liblftp_tasks SHARED
  $<TARGET_OBJECTS:lftp_tasks_core>
  $<TARGET_OBJECTS:lftp_gnulib>)
set_target_properties(liblftp_tasks PROPERTIES
  OUTPUT_NAME lftp-tasks VERSION 0.0.0 SOVERSION 0)
target_link_libraries(liblftp_tasks PRIVATE
  lftp_config lftp_syslibs lftp_terminfo lftp_zlib lftp_tls lftp_expat lftp_idn2)

add_library(liblftp_jobs SHARED $<TARGET_OBJECTS:lftp_jobs_core>)
set_target_properties(liblftp_jobs PROPERTIES
  OUTPUT_NAME lftp-jobs VERSION 0.0.0 SOVERSION 0)
target_link_libraries(liblftp_jobs
  PUBLIC liblftp_tasks
  PRIVATE lftp_config)

# Unversioned shared libraries (-avoid-version) and modules (no "lib" prefix).
add_library(liblftp-pty SHARED $<TARGET_OBJECTS:lftp_pty>)
set_target_properties(liblftp-pty PROPERTIES OUTPUT_NAME lftp-pty)
target_link_libraries(liblftp-pty PUBLIC liblftp_tasks PRIVATE lftp_config lftp_syslibs)

add_library(liblftp-network SHARED $<TARGET_OBJECTS:lftp_network>)
set_target_properties(liblftp-network PROPERTIES OUTPUT_NAME lftp-network)
target_link_libraries(liblftp-network PUBLIC liblftp_tasks
  PRIVATE lftp_config lftp_syslibs lftp_zlib lftp_tls lftp_idn2)

# lftp_module(<name> <objects> [LINK <library>...])
function(lftp_module name objects)
  cmake_parse_arguments(PARSE_ARGV 2 arg "" "" "LINK")
  add_library(${name} MODULE $<TARGET_OBJECTS:${objects}>)
  set_target_properties(${name} PROPERTIES PREFIX "")
  target_link_libraries(${name} PRIVATE lftp_config ${arg_LINK})
endfunction()
lftp_module(proto-ftp lftp_proto_ftp LINK liblftp-network liblftp_tasks)
lftp_module(proto-http lftp_proto_http LINK liblftp-network liblftp_tasks lftp_expat)
lftp_module(proto-file lftp_proto_file LINK liblftp_tasks)
lftp_module(proto-fish lftp_proto_fish LINK liblftp-network liblftp-pty liblftp_tasks)
lftp_module(proto-sftp lftp_proto_sftp LINK liblftp-network liblftp-pty liblftp_tasks)
lftp_module(cmd-mirror lftp_cmd_mirror LINK liblftp_jobs liblftp_tasks)
lftp_module(cmd-sleep lftp_cmd_sleep LINK liblftp_jobs liblftp_tasks)
lftp_module(cmd-torrent lftp_cmd_torrent LINK liblftp-network liblftp_jobs liblftp_tasks)
endif()

# The program finds the command modules (cmd_mirror_module_init, ...) with
# dlsym(RTLD_DEFAULT), so nothing references them: link every object of the
# archives, and export the symbols (-rdynamic).
if(LFTP_WITH_MODULES)
  set(LFTP_WHOLE_LIBS liblftp_jobs liblftp_tasks)
else()
  set(LFTP_WHOLE_LIBS "$<LINK_LIBRARY:WHOLE_ARCHIVE,liblftp_jobs,liblftp_tasks>")
endif()

if(LFTP_WITH_API)
  lftp_source_list(api_files liblftp_api_la_SOURCES)
  if(LFTP_WITH_MODULES)
    add_library(liblftp_api SHARED ${api_files})
    set_target_properties(liblftp_api PROPERTIES VERSION 0.0.0 SOVERSION 0)
  else()
    add_library(liblftp_api STATIC ${api_files})
  endif()
  set_target_properties(liblftp_api PROPERTIES OUTPUT_NAME lftp-api)
  target_compile_options(liblftp_api PRIVATE
    -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow)
  target_link_libraries(liblftp_api PRIVATE "$<BUILD_INTERFACE:lftp_config>")
  if(LFTP_WITH_MODULES)
    target_link_libraries(liblftp_api PUBLIC liblftp_jobs liblftp_tasks)
  else()
    # As in the lftp program and the tests, a program that uses the static
    # API links every object of the archives, in archive order: that order
    # decides static initialisation (see above), and which objects a linker
    # picks from an archive depends on what the program calls. In the build
    # tree the programs name the archives themselves.
    target_link_libraries(liblftp_api PUBLIC "$<BUILD_INTERFACE:liblftp_jobs>")
    target_link_libraries(liblftp_api PUBLIC "$<BUILD_INTERFACE:liblftp_tasks>")
    target_link_libraries(liblftp_api INTERFACE
      "$<INSTALL_INTERFACE:$<LINK_LIBRARY:WHOLE_ARCHIVE,lftp::jobs,lftp::tasks>>")
  endif()
endif()

lftp_source_list(lftp_files lftp_SOURCES)
add_executable(lftp ${lftp_files})
set_target_properties(lftp PROPERTIES ENABLE_EXPORTS ON)
target_link_libraries(lftp PRIVATE
  lftp_config lftp_readline lftp_syslibs lftp_terminfo ${LFTP_WHOLE_LIBS})

# ---- Installation ----------------------------------------------------------
# What `make install` of src/Makefile.am installs: the program, the libraries
# (static archives, or shared libraries and modules with LFTP_WITH_MODULES),
# the scripts and, with the API, include/lftp/api.h. Everything is exported as
# lftp::<name> (see the package rules in the top-level CMakeLists.txt).
# libtool installs shared libraries and modules as 755; Debian's CMake makes
# them 644 (CMAKE_INSTALL_SO_NO_EXE), and the gate checks the modes. Static
# archives stay 644, so only the modular build gets explicit permissions.
set(lftp_shared_perms "")
if(LFTP_WITH_MODULES)
  set(lftp_shared_perms PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
      GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
endif()
set(lftp_installed_libs liblftp_tasks liblftp_jobs)
if(LFTP_WITH_API)
  list(APPEND lftp_installed_libs liblftp_api)
endif()
foreach(lib IN LISTS lftp_installed_libs)
  string(REGEX REPLACE "^liblftp_" "" export_name "${lib}")
  set_target_properties(${lib} PROPERTIES EXPORT_NAME ${export_name})
endforeach()
install(TARGETS ${lftp_installed_libs} EXPORT lftp-targets ${lftp_shared_perms}
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(TARGETS lftp RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(PROGRAMS lftpget DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(PROGRAMS import-ncftp import-netscape verify-file
                 convert-mozilla-cookies xdg-move
        DESTINATION "${CMAKE_INSTALL_DATADIR}/lftp")
if(LFTP_WITH_API)
  install(FILES "${CMAKE_SOURCE_DIR}/include/lftp/api.h"
          DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/lftp")
endif()

if(LFTP_WITH_MODULES)
  # Modules and the libraries only they use: <libdir>/lftp/<version>/. The
  # libraries and modules there find their siblings through $ORIGIN, and
  # liblftp-tasks/-jobs, which they link, in the main library directory two
  # levels up. The relative paths keep the installation relocatable
  # (`cmake --install --prefix` elsewhere) and never point into the build tree.
  set(lftp_module_dir "${CMAKE_INSTALL_LIBDIR}/lftp/${LFTP_VERSION}")
  install(TARGETS liblftp-pty liblftp-network
          proto-ftp proto-http proto-file proto-fish proto-sftp
          cmd-mirror cmd-sleep cmd-torrent
          LIBRARY DESTINATION "${lftp_module_dir}" ${lftp_shared_perms})
  set_target_properties(liblftp-pty liblftp-network
    proto-ftp proto-http proto-file proto-fish proto-sftp
    cmd-mirror cmd-sleep cmd-torrent
    PROPERTIES INSTALL_RPATH "$ORIGIN;$ORIGIN/../..")
  set_target_properties(${lftp_installed_libs} PROPERTIES INSTALL_RPATH "$ORIGIN")
  file(RELATIVE_PATH lftp_bin_to_lib
       "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_FULL_LIBDIR}")
  set_target_properties(lftp PROPERTIES
    INSTALL_RPATH "$ORIGIN/${lftp_bin_to_lib}")
endif()
