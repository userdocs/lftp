# Test programs and scripts, as listed in tests/Makefile.am (check_PROGRAMS,
# check_SCRIPTS). tools/dev/compare-sources.sh keeps the lists equal. Every
# test runs in this directory of the build tree, because the scripts start
# ../src/lftp. Each program is built from <name>.cc.
set(lftp_test_programs ftp-mlsd ftp-list http-get ftp-cls-l)
set(lftp_test_api_programs api-policy api-settings api-bookmarks-cache api-sessions api-c-abi)
set(lftp_test_scripts module1 lftp-https-get lftp-queue-kill)

set(lftp_test_programs_built ${lftp_test_programs})
if(LFTP_WITH_API)
  list(APPEND lftp_test_programs_built ${lftp_test_api_programs})
endif()

foreach(test IN LISTS lftp_test_programs_built)
  add_executable(${test} ${test}.cc)
  target_link_libraries(${test} PRIVATE lftp_config lftp_syslibs
    $<LINK_LIBRARY:WHOLE_ARCHIVE,liblftp_jobs,liblftp_tasks>)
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

# Exit status 77 means "skipped", as in Automake.
set_tests_properties(${lftp_test_programs_built} ${lftp_test_scripts}
                     PROPERTIES SKIP_RETURN_CODE 77)
