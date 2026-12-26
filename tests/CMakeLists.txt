# Test programs and scripts, as listed in tests/Makefile.am (check_PROGRAMS,
# check_SCRIPTS). tools/dev/compare-sources.sh keeps the lists equal. Every
# test runs in this directory of the build tree, because the scripts start
# ../src/lftp. Each program is built from <name>.cc.
set(lftp_test_programs ftp-mlsd ftp-list http-get ftp-cls-l proto-line-breaks mirror-http
  ftp-mirror-links ftp-list-marks url-round-trip upload-resume hostile-replies)
set(lftp_test_api_programs api-policy api-settings api-bookmarks-cache api-sessions api-c-abi api-fs-local api-fs-remote api-jobs)
set(lftp_test_scripts module1 lftp-https-get lftp-queue-kill lftp-url-names lftp-line-breaks
  lftp-mirror-script lftp-mirror-links lftp-listing-guards)
set(module1_la_SOURCES module1.cc)

set(lftp_test_programs_built ${lftp_test_programs})
if(LFTP_WITH_API)
  list(APPEND lftp_test_programs_built ${lftp_test_api_programs})
endif()

if(LFTP_WITH_MODULES)
  set(lftp_test_libs liblftp_jobs liblftp_tasks)
else()
  set(lftp_test_libs "$<LINK_LIBRARY:WHOLE_ARCHIVE,liblftp_jobs,liblftp_tasks>")
endif()

foreach(test IN LISTS lftp_test_programs_built)
  add_executable(${test} ${test}.cc)
  target_link_libraries(${test} PRIVATE lftp_config lftp_syslibs
    ${lftp_test_libs})
  if(test STREQUAL "hostile-replies")
    target_compile_options(${test} PRIVATE
      -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow)
  endif()
  if(test MATCHES "^api-")
    target_compile_options(${test} PRIVATE
      -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow)
    target_link_libraries(${test} PRIVATE liblftp_api)
  endif()
  add_test(NAME ${test} COMMAND ${test}
           WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endforeach()

foreach(test IN LISTS lftp_test_scripts)
  add_test(NAME ${test} COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/${test}"
           WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endforeach()

# lftp fixes the place of its files before main(), so a test program makes
# lftp's directories before private-home.h gives it its own: LFTP_HOME keeps
# them out of the home of whoever runs the tests (as in tests/Makefile.am).
set(lftp_test_environment "LFTP_HOME=${CMAKE_CURRENT_BINARY_DIR}")

# With modules the protocols are shared objects found through LFTP_MODULE_PATH
# (as in tests/Makefile.am, whose libtool directory is .libs here too), and
# module1 is the test module that tests/module1 loads from tests/.libs.
if(LFTP_WITH_MODULES)
  add_library(module1 MODULE ${module1_la_SOURCES})
  set_target_properties(module1 PROPERTIES PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/.libs")
  target_link_libraries(module1 PRIVATE lftp_config liblftp_jobs liblftp_tasks)
  list(APPEND lftp_test_environment
    "LFTP_MODULE_PATH=${CMAKE_BINARY_DIR}/src:${CMAKE_CURRENT_BINARY_DIR}/.libs")
endif()

# Exit status 77 means "skipped", as in Automake.
set_tests_properties(${lftp_test_programs_built} ${lftp_test_scripts}
  PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT "${lftp_test_environment}")
