# Version string: .tarball-version, else `git describe`, else UNKNOWN.
# Sets <var> in the caller's scope. Follows build-aux/git-version-gen.
function(lftp_read_version var)
  set(version "")
  set(tarball "${CMAKE_CURRENT_SOURCE_DIR}/.tarball-version")
  if(EXISTS "${tarball}")
    file(STRINGS "${tarball}" lines LIMIT_COUNT 1)
    list(GET lines 0 version)
    string(STRIP "${version}" version)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${tarball}")
  endif()
  if(version STREQUAL "" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
    find_package(Git QUIET)
    if(GIT_FOUND)
      execute_process(
        COMMAND "${GIT_EXECUTABLE}" describe --tags --match "v[0-9]*"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE described ERROR_QUIET RESULT_VARIABLE rc
        OUTPUT_STRIP_TRAILING_WHITESPACE)
      if(rc EQUAL 0 AND NOT described STREQUAL "")
        # v4.9.3-12-gabc -> 4.9.3.12-gabc: drop the 'v', first '-' becomes '.'.
        string(REGEX REPLACE "^v" "" described "${described}")
        string(FIND "${described}" "-" pos)
        if(pos GREATER -1)
          string(SUBSTRING "${described}" 0 ${pos} head)
          math(EXPR next "${pos} + 1")
          string(SUBSTRING "${described}" ${next} -1 tail)
          set(version "${head}.${tail}")
        else()
          set(version "${described}")
        endif()
      endif()
    endif()
  endif()
  if(version STREQUAL "")
    set(version "UNKNOWN")
  endif()
  set(${var} "${version}" PARENT_SCOPE)
endfunction()
