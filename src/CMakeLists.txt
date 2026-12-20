# Static libraries and the lftp program. The source lists live in sources.cmake
# under the names src/Makefile.am uses; tools/dev/compare-sources.sh keeps them
# equal.
include("${CMAKE_CURRENT_SOURCE_DIR}/sources.cmake")

if(LFTP_WITH_MODULES)
  message(FATAL_ERROR "LFTP_WITH_MODULES is not supported yet by this CMake build.")
endif()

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
target_link_libraries(liblftp_tasks PRIVATE
  lftp_config lftp_syslibs lftp_terminfo lftp_zlib lftp_tls lftp_expat lftp_idn2)

lftp_object_library(lftp_jobs_core liblftp_jobs_la_SOURCES)
add_library(liblftp_jobs STATIC
  $<TARGET_OBJECTS:lftp_jobs_core>
  $<TARGET_OBJECTS:lftp_cmd_mirror>
  $<TARGET_OBJECTS:lftp_cmd_sleep>
  $<TARGET_OBJECTS:lftp_cmd_torrent>)
set_target_properties(liblftp_jobs PROPERTIES OUTPUT_NAME lftp-jobs)
target_link_libraries(liblftp_jobs
  PUBLIC liblftp_tasks
  PRIVATE lftp_config)

# The program finds the command modules (cmd_mirror_module_init, ...) with
# dlsym(RTLD_DEFAULT), so nothing references them: link every object of the
# archives, and export the symbols (-rdynamic).
set(LFTP_WHOLE_LIBS "$<LINK_LIBRARY:WHOLE_ARCHIVE,liblftp_jobs,liblftp_tasks>")

if(LFTP_WITH_API)
  lftp_source_list(api_files liblftp_api_la_SOURCES)
  add_library(liblftp_api STATIC ${api_files})
  set_target_properties(liblftp_api PROPERTIES OUTPUT_NAME lftp-api)
  target_compile_options(liblftp_api PRIVATE
    -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow)
  target_link_libraries(liblftp_api
    PUBLIC liblftp_jobs liblftp_tasks
    PRIVATE lftp_config)
endif()

lftp_source_list(lftp_files lftp_SOURCES)
add_executable(lftp ${lftp_files})
set_target_properties(lftp PROPERTIES ENABLE_EXPORTS ON)
target_link_libraries(lftp PRIVATE
  lftp_config lftp_readline lftp_syslibs lftp_terminfo ${LFTP_WHOLE_LIBS})
