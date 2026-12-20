# Translations: each po/<lang>.po is compiled with msgfmt and installed as
# <localedir>/<lang>/LC_MESSAGES/lftp.mo, as po/Makefile.in.in does (the
# languages are ALL_LINGUAS of configure.ac, and tools/dev/cmake-gate.sh
# compares the installed files with Autotools').
if(LFTP_ENABLE_NLS)
  find_program(LFTP_MSGFMT msgfmt)
  if(NOT LFTP_MSGFMT)
    message(FATAL_ERROR "msgfmt was not found. Install gettext, or configure "
            "with -DLFTP_ENABLE_NLS=OFF to build without translations.")
  endif()
  file(GLOB lftp_po_files CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.po")
  list(SORT lftp_po_files)
  set(lftp_mo_files "")
  foreach(po IN LISTS lftp_po_files)
    get_filename_component(lang "${po}" NAME_WE)
    set(mo "${CMAKE_CURRENT_BINARY_DIR}/${lang}/lftp.mo")
    add_custom_command(
      OUTPUT "${mo}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/${lang}"
      COMMAND "${LFTP_MSGFMT}" -o "${mo}" "${po}"
      DEPENDS "${po}"
      COMMENT "Compiling ${lang}.po"
      VERBATIM)
    list(APPEND lftp_mo_files "${mo}")
    install(FILES "${mo}"
            DESTINATION "${CMAKE_INSTALL_LOCALEDIR}/${lang}/LC_MESSAGES")
  endforeach()
  if(NOT lftp_mo_files)
    message(FATAL_ERROR "No *.po files found in ${CMAKE_CURRENT_SOURCE_DIR}.")
  endif()
  add_custom_target(lftp_translations ALL DEPENDS ${lftp_mo_files})
endif()
