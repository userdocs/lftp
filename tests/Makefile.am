check_PROGRAMS = ftp-mlsd ftp-list http-get ftp-cls-l proto-line-breaks mirror-http ftp-mirror-links ftp-list-marks url-round-trip upload-resume hostile-replies
if WITH_API
  check_PROGRAMS += api-policy api-settings api-bookmarks-cache api-sessions api-c-abi api-fs-local api-fs-remote api-jobs
endif
check_SCRIPTS = module1 lftp-https-get lftp-queue-kill lftp-url-names lftp-line-breaks lftp-mirror-script lftp-mirror-links lftp-listing-guards

ftp_mlsd_SOURCES = ftp-mlsd.cc
ftp_list_SOURCES = ftp-list.cc
ftp_cls_l_SOURCES = ftp-cls-l.cc
http_get_SOURCES = http-get.cc
proto_line_breaks_SOURCES = proto-line-breaks.cc
mirror_http_SOURCES = mirror-http.cc
ftp_mirror_links_SOURCES = ftp-mirror-links.cc
ftp_list_marks_SOURCES = ftp-list-marks.cc
url_round_trip_SOURCES = url-round-trip.cc
upload_resume_SOURCES = upload-resume.cc
hostile_replies_SOURCES = hostile-replies.cc
hostile_replies_CXXFLAGS = $(AM_CXXFLAGS) -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow

# lftp fixes the place of its files before main(), so a test program makes
# lftp's directories before private-home.h gives it its own: this keeps them
# out of the home of whoever runs the tests.
AM_TESTS_ENVIRONMENT = LFTP_HOME='$(abs_builddir)'; export LFTP_HOME;

AM_CPPFLAGS = -I$(top_srcdir)/include -I$(top_srcdir)/lib -I$(top_srcdir)/trio -I$(top_srcdir)/src

if WITH_MODULES
  PROTO_FTP =
  PROTO_HTTP =
  PROTO_SFTP =
  PROTO_FISH =
  TESTS_ENVIRONMENT = LFTP_MODULE_PATH=$(top_builddir)/src/.libs:$(builddir)/.libs
else
  PROTO_FTP  = $(top_builddir)/src/proto-ftp.la
  PROTO_HTTP = $(top_builddir)/src/proto-http.la
  PROTO_SFTP = $(top_builddir)/src/proto-sftp.la
  PROTO_FISH = $(top_builddir)/src/proto-fish.la
endif

LIBTASKS = $(top_builddir)/src/liblftp-tasks.la
LIBJOBS  = $(top_builddir)/src/liblftp-jobs.la

ftp_mlsd_LDADD = $(PROTO_FTP) $(LIBTASKS)
ftp_list_LDADD = $(PROTO_FTP) $(LIBTASKS)
ftp_cls_l_LDADD = $(PROTO_FTP) $(LIBJOBS) $(LIBTASKS)
http_get_LDADD = $(PROTO_HTTP) $(LIBTASKS)
proto_line_breaks_LDADD = $(PROTO_FTP) $(PROTO_FISH) $(LIBTASKS)
mirror_http_LDADD = $(LIBTASKS)
ftp_mirror_links_LDADD = $(LIBTASKS)
ftp_list_marks_LDADD = $(PROTO_FTP) $(LIBTASKS)
url_round_trip_LDADD = $(LIBTASKS)
upload_resume_LDADD = $(PROTO_FTP) $(LIBTASKS)
hostile_replies_LDADD = $(PROTO_FTP) $(PROTO_HTTP) $(PROTO_SFTP) $(PROTO_FISH) $(LIBJOBS) $(LIBTASKS)
if WITH_API
  api_policy_SOURCES = api-policy.cc
  api_policy_CXXFLAGS = $(AM_CXXFLAGS) -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow
  api_policy_LDADD = $(top_builddir)/src/liblftp-api.la $(LIBJOBS) $(LIBTASKS)

  api_settings_SOURCES = api-settings.cc
  api_settings_CXXFLAGS = $(AM_CXXFLAGS) -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow
  api_settings_LDADD = $(top_builddir)/src/liblftp-api.la $(LIBJOBS) $(LIBTASKS)

  api_bookmarks_cache_SOURCES = api-bookmarks-cache.cc
  api_bookmarks_cache_CXXFLAGS = $(AM_CXXFLAGS) -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow
  api_bookmarks_cache_LDADD = $(top_builddir)/src/liblftp-api.la $(LIBJOBS) $(LIBTASKS)

  api_sessions_SOURCES = api-sessions.cc
  api_sessions_CXXFLAGS = $(AM_CXXFLAGS) -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow
  api_sessions_LDADD = $(top_builddir)/src/liblftp-api.la $(PROTO_FTP) $(PROTO_HTTP) $(LIBJOBS) $(LIBTASKS)

  api_c_abi_SOURCES = api-c-abi.cc
  api_c_abi_CPPFLAGS = -I$(top_builddir)/lib -I$(top_srcdir)/lib -I$(top_srcdir)/include
  api_c_abi_CXXFLAGS = $(AM_CXXFLAGS) -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow
  api_c_abi_LDADD = $(top_builddir)/src/liblftp-api.la $(LIBJOBS) $(LIBTASKS)

  api_fs_local_SOURCES = api-fs-local.cc
  api_fs_local_CXXFLAGS = $(AM_CXXFLAGS) -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow
  api_fs_local_LDADD = $(top_builddir)/src/liblftp-api.la $(LIBJOBS) $(LIBTASKS)

  api_fs_remote_SOURCES = api-fs-remote.cc
  api_fs_remote_CXXFLAGS = $(AM_CXXFLAGS) -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow
  api_fs_remote_LDADD = $(top_builddir)/src/liblftp-api.la $(PROTO_FTP) $(PROTO_HTTP) $(PROTO_SFTP) $(PROTO_FISH) $(LIBJOBS) $(LIBTASKS)

  api_jobs_SOURCES = api-jobs.cc
  api_jobs_CXXFLAGS = $(AM_CXXFLAGS) -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow
  api_jobs_LDADD = $(top_builddir)/src/liblftp-api.la $(PROTO_FTP) $(PROTO_HTTP) $(PROTO_SFTP) $(PROTO_FISH) $(LIBJOBS) $(LIBTASKS)
endif

check_LTLIBRARIES = module1.la
module1_la_SOURCES = module1.cc
module1_la_LDFLAGS  = -module -avoid-version -rpath $(abs_builddir)/.libs

TESTS = $(check_PROGRAMS) $(check_SCRIPTS)
EXTRA_DIST = $(check_SCRIPTS) api-mock-ftp.h api-mock-fs.h private-home.h
