/*
 * lftp - file transfer program
 *
 * Copyright (c) 2026 by lftp contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <config.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "api/ApiPolicy.h"
#include "api/ConfinedDir.h"
#include "api/FsPath.h"
#include "configmake.h"
#include "misc.h"
#include "url.h"

#ifndef O_CLOEXEC
# define O_CLOEXEC 0
#endif
// gnulib defines a flag the system lacks as 0.
#if defined(O_PATH) && O_PATH
# define LFTP_API_WALK_BY_FD 1
#endif

namespace lftp_api {

// The settings a client can meet, by canonical name. A setting which lftp
// registers and this table does not list is closed to clients, under every
// switch; the test of this table fails for it.
namespace {

const ApiSettingClass PLAIN = API_SETTING_PLAIN;
const ApiSettingClass ROUTING = API_SETTING_ROUTING;
const ApiSettingClass TRUST = API_SETTING_TRUST;
const ApiSettingClass CLOSED = API_SETTING_CLOSED;
const ApiSettingClass HOST = API_SETTING_HOST;

const unsigned NEEDS_SSL = API_SETTING_SSL;
const unsigned NEEDS_OPENSSL = API_SETTING_OPENSSL;
const unsigned NEEDS_DNSSEC = API_SETTING_DNSSEC;
const unsigned NEEDS_INET6 = API_SETTING_INET6;
const unsigned IN_TORRENT = API_SETTING_TORRENT;
const unsigned IN_PROGRAM = API_SETTING_PROGRAM;

const ApiSettingRule kSettingRules[] = {
   {"ftp:abor-max-wait", PLAIN, 0, 0, 0},
   {"ftp:acct", PLAIN, 0, 0, 0},
   {"ftp:anon-pass", PLAIN, 0, 0, 0},
   {"ftp:anon-user", PLAIN, 0, 0, 0},
   {"ftp:auto-sync-mode", CLOSED, 0, 0, 0},
   {"ftp:auto-passive-mode", PLAIN, 0, 0, 0},
   {"ftp:bind-data-socket", PLAIN, 0, 0, 0},
   {"ftp:catch-size", PLAIN, 0, 0, 0},
   {"ftp:charset", PLAIN, 0, 0, 0},
   {"ftp:client", PLAIN, 0, 0, 0},
   {"ftp:compressed-re", CLOSED, 0, 0, 0},
   {"ftp:device-prefix", PLAIN, 0, 0, 0},
   {"ftp:fix-pasv-address", ROUTING, 0, 0, 0},
   {"ftp:ignore-pasv-address", ROUTING, 0, 0, 0},
   {"ftp:fxp-force", PLAIN, 0, 0, 0},
   {"ftp:fxp-passive-source", PLAIN, 0, 0, 0},
   {"ftp:fxp-passive-sscn", PLAIN, 0, 0, 0},
   {"ftp:home", PLAIN, 0, 0, 0},
   {"ftp:site", ROUTING, 0, 0, 0},
   {"ftp:site-group", ROUTING, 0, 0, 0},
   {"ftp:lang", PLAIN, 0, 0, 0},
   {"ftp:list-empty-ok", PLAIN, 0, 0, 0},
   {"ftp:list-options", PLAIN, 0, 0, 0},
   {"ftp:mode-z-level", PLAIN, 0, 0, 0},
   {"ftp:nop-interval", PLAIN, 0, 0, 0},
   {"ftp:passive-mode", PLAIN, 0, 0, 0},
   {"ftp:port-range", PLAIN, 0, 0, 0},
   {"ftp:port-ipv4", ROUTING, 0, 0, 0},
   {"ftp:prefer-epsv", PLAIN, 0, 0, 0},
   {"ftp:proxy", ROUTING, 0, 0, 0},
   {"ftp:proxy-auth-type", ROUTING, 0, 0, 0},
   {"ftp:rest-list", PLAIN, 0, 0, 0},
   {"ftp:rest-stor", PLAIN, 0, 0, 0},
   {"ftp:timezone", PLAIN, 0, 0, 0},
   {"ftp:too-many-re", CLOSED, 0, 0, 0},
   {"ftp:skey-allow", ROUTING, 0, 0, 0},
   {"ftp:skey-force", ROUTING, 0, 0, 0},
   {"ftp:netkey-allow", ROUTING, 0, 0, 0},
   {"ftp:stat-interval", PLAIN, 0, 0, 0},
   {"ftp:strict-multiline", PLAIN, 0, 0, 0},
   {"ftp:sync-mode", PLAIN, 0, 0, 0},
   {"ftp:trust-feat", ROUTING, 0, 0, 0},
   {"ftp:use-abor", PLAIN, 0, 0, 0},
   {"ftp:use-allo", PLAIN, 0, 0, 0},
   {"ftp:use-feat", PLAIN, 0, 0, 0},
   {"ftp:use-fxp", PLAIN, 0, 0, 0},
   {"ftp:use-hftp", ROUTING, 0, 0, 0},
   {"ftp:use-mdtm", PLAIN, 0, 0, 0},
   {"ftp:use-mdtm-overloaded", PLAIN, 0, 0, 0},
   {"ftp:use-mlsd", PLAIN, 0, 0, 0},
   {"ftp:use-mode-z", PLAIN, 0, 0, 0},
   {"ftp:use-pret", PLAIN, 0, 0, 0},
   {"ftp:use-site-chmod", PLAIN, 0, 0, 0},
   {"ftp:use-site-idle", PLAIN, 0, 0, 0},
   {"ftp:use-site-utime", PLAIN, 0, 0, 0},
   {"ftp:use-site-utime2", PLAIN, 0, 0, 0},
   {"ftp:use-size", PLAIN, 0, 0, 0},
   {"ftp:use-stat", PLAIN, 0, 0, 0},
   {"ftp:use-stat-for-list", PLAIN, 0, 0, 0},
   {"ftp:use-telnet-iac", PLAIN, 0, 0, 0},
   {"ftp:use-tvfs", PLAIN, 0, 0, 0},
   {"ftp:use-ip-tos", PLAIN, 0, 0, 0},
   {"ftp:use-utf8", PLAIN, 0, 0, 0},
   {"ftp:use-quit", PLAIN, 0, 0, 0},
   {"ftp:verify-address", ROUTING, 0, 0, 0},
   {"ftp:verify-port", ROUTING, 0, 0, 0},
   {"ftp:web-mode", PLAIN, 0, 0, 0},
   {"ftp:waiting-150-timeout", PLAIN, 0, 0, 0},
   {"ftp:retry-530", CLOSED, 0, 0, 0},
   {"ftp:retry-530-anonymous", CLOSED, 0, 0, 0},
   {"ftp:ssl-allow", ROUTING, NEEDS_SSL, 0, 0},
   {"ftp:ssl-force", ROUTING, NEEDS_SSL, 0, 0},
   {"ftp:ssl-protect-data", ROUTING, NEEDS_SSL, 0, 0},
   {"ftp:ssl-protect-fxp", ROUTING, NEEDS_SSL, 0, 0},
   {"ftp:ssl-protect-list", ROUTING, NEEDS_SSL, 0, 0},
   {"ftp:ssl-auth", ROUTING, NEEDS_SSL, 0, 0},
   {"ftp:ssl-allow-anonymous", ROUTING, NEEDS_SSL, 0, 0},
   {"ftp:ssl-use-ccc", ROUTING, NEEDS_SSL, 0, 0},
   {"ftp:ssl-shutdown-timeout", PLAIN, NEEDS_SSL, 0, 0},
   {"ftp:ssl-data-use-keys", ROUTING, NEEDS_SSL, 0, 0},
   {"ftp:ssl-copy-sid", ROUTING, NEEDS_SSL, 0, 0},

   {"ftps:initial-prot", ROUTING, NEEDS_SSL, 0, 0},

   {"hftp:cache", PLAIN, 0, 0, 0},
   {"hftp:cache-control", PLAIN, 0, 0, 0},
   {"hftp:decode", PLAIN, 0, 0, 0},
   {"hftp:proxy", ROUTING, 0, 0, 0},
   {"hftp:use-authorization", ROUTING, 0, 0, 0},
   {"hftp:use-head", PLAIN, 0, 0, 0},
   {"hftp:use-mkcol", PLAIN, 0, 0, 0},
   {"hftp:use-propfind", PLAIN, 0, 0, 0},
   {"hftp:use-range", PLAIN, 0, 0, 0},
   {"hftp:use-allprop", PLAIN, 0, 0, 0},
   {"hftp:use-type", PLAIN, 0, 0, 0},

   {"http:accept", PLAIN, 0, 0, 0},
   {"http:accept-language", PLAIN, 0, 0, 0},
   {"http:accept-charset", PLAIN, 0, 0, 0},
   {"http:accept-encoding", PLAIN, 0, 0, 0},
   {"http:authorization", PLAIN, 0, 0, 0},
   {"http:cache", PLAIN, 0, 0, 0},
   {"http:cache-control", PLAIN, 0, 0, 0},
   {"http:decode", PLAIN, 0, 0, 0},
   {"http:proxy", ROUTING, 0, 0, 0},
   {"http:use-mkcol", PLAIN, 0, 0, 0},
   {"http:use-propfind", PLAIN, 0, 0, 0},
   {"http:use-range", PLAIN, 0, 0, 0},
   {"http:use-allprop", PLAIN, 0, 0, 0},
   {"http:user-agent", PLAIN, 0, 0, 0},
   {"http:cookie", PLAIN, 0, 0, 0},
   {"http:set-cookies", ROUTING, 0, 0, 0},
   {"http:post-content-type", PLAIN, 0, 0, 0},
   {"http:put-method", PLAIN, 0, 0, 0},
   {"http:put-content-type", PLAIN, 0, 0, 0},
   {"http:referer", PLAIN, 0, 0, 0},

   {"https:proxy", ROUTING, NEEDS_SSL, 0, 0},

   {"net:idle", PLAIN, 0, 0, 0},
   {"net:limit-max", PLAIN, 0, 0, 0},
   {"net:limit-rate", PLAIN, 0, 0, 0},
   {"net:limit-total-max", PLAIN, 0, 0, 0},
   {"net:limit-total-rate", PLAIN, 0, 0, 0},
   {"net:max-retries", PLAIN, 0, 0, 0},
   {"net:persist-retries", PLAIN, 0, 0, 0},
   {"net:no-proxy", ROUTING, 0, 0, 0},
   {"net:reconnect-interval-base", PLAIN, 0, 0, 0},
   {"net:reconnect-interval-multiplier", PLAIN, 0, 0, 0},
   {"net:reconnect-interval-max", PLAIN, 0, 0, 0},
   {"net:socket-buffer", PLAIN, 0, 0, 0},
   {"net:socket-maxseg", PLAIN, 0, 0, 0},
   {"net:socket-bind-ipv4", ROUTING, 0, 0, 0},
   {"net:timeout", PLAIN, 0, 0, 0},
   {"net:connection-limit", PLAIN, 0, 0, 0},
   {"net:connection-limit-timer", PLAIN, 0, 0, 0},
   {"net:connection-takeover", PLAIN, 0, 0, 0},
   {"net:socket-bind-ipv6", ROUTING, NEEDS_INET6, 0, 0},

   {"mirror:sort-by", PLAIN, 0, 0, 0},
   {"mirror:order", PLAIN, 0, 0, 0},
   {"mirror:parallel-directories", PLAIN, 0, 0, 0},
   {"mirror:parallel-transfer-count", PLAIN, 0, 0, 0},
   {"mirror:exclude-regex", CLOSED, 0, 0, 0},
   {"mirror:include-regex", CLOSED, 0, 0, 0},
   {"mirror:use-pget-n", PLAIN, 0, 0, 0},
   {"mirror:set-permissions", PLAIN, 0, 0, 0},
   {"mirror:dereference", PLAIN, 0, 0, 0},
   {"mirror:skip-noaccess", PLAIN, 0, 0, 0},
   {"mirror:no-empty-dirs", PLAIN, 0, 0, 0},
   {"mirror:require-source", PLAIN, 0, 0, 0},
   {"mirror:overwrite", PLAIN, 0, 0, 0},

   {"sftp:auto-confirm", TRUST, 0, 0, 0},
   {"sftp:max-packets-in-flight", PLAIN, 0, 0, 0},
   {"sftp:protocol-version", PLAIN, 0, 0, 0},
   {"sftp:size-read", PLAIN, 0, 0, 0},
   {"sftp:size-write", PLAIN, 0, 0, 0},
   {"sftp:connect-program", HOST, 0, 0, 0},
   {"sftp:server-program", HOST, 0, 0, 0},
   {"sftp:charset", PLAIN, 0, 0, 0},
   {"sftp:use-full-path", PLAIN, 0, 0, 0},

   {"fish:auto-confirm", TRUST, 0, 0, 0},
   {"fish:shell", HOST, 0, 0, 0},
   {"fish:connect-program", HOST, 0, 0, 0},
   {"fish:charset", PLAIN, 0, 0, 0},
   {"fish:use-list-marker", TRUST, 0, 0, 0},

   {"file:charset", PLAIN, 0, 0, 0},
   {"file:use-lock", TRUST, 0, 0, 0},
   {"file:use-fallocate", PLAIN, 0, 0, 0},

   {"dns:cache-enable", PLAIN, 0, 0, 0},
   {"dns:cache-expire", PLAIN, 0, 0, 0},
   {"dns:cache-size", PLAIN, 0, 0, 0},
   {"dns:fatal-timeout", PLAIN, 0, 0, 0},
   {"dns:max-retries", PLAIN, 0, 0, 0},
   {"dns:name", ROUTING, 0, 0, 0},
   {"dns:order", ROUTING, 0, 0, 0},
   {"dns:SRV-query", ROUTING, 0, 0, 0},
   {"dns:use-fork", HOST, 0, 0, 0},
   {"dns:strict-dnssec", ROUTING, NEEDS_DNSSEC, 0, 0},

   {"xfer:destination-directory", PLAIN, 0, 0, 0},
   {"xfer:verify", HOST, 0, 0, 0},
   {"xfer:verify-command", HOST, 0, 0, 0},
   {"xfer:auto-rename", PLAIN, 0, 0, 0},
   {"xfer:use-temp-file", PLAIN, 0, 0, 0},
   {"xfer:temp-file-name", PLAIN, 0, 0, 0},
   {"xfer:timeout", PLAIN, 0, 0, 0},
   {"xfer:clobber", PLAIN, 0, 0, 0},
   {"xfer:make-backup", PLAIN, 0, 0, 0},
   {"xfer:keep-backup", PLAIN, 0, 0, 0},
   {"xfer:backup-suffix", PLAIN, 0, 0, 0},
   {"xfer:parallel", PLAIN, 0, 0, 0},
   {"xfer:rate-period", PLAIN, 0, 0, 0},
   {"xfer:eta-period", PLAIN, 0, 0, 0},
   {"xfer:max-redirections", PLAIN, 0, 0, 0},
   {"xfer:buffer-size", PLAIN, 0, 0, 0},
   {"xfer:disk-full-fatal", PLAIN, 0, 0, 0},
   {"xfer:eta-terse", PLAIN, 0, 0, 0},

   {"ssl:ca-file", TRUST, NEEDS_SSL, 0, 0},
   {"ssl:crl-file", TRUST, NEEDS_SSL, 0, 0},
   {"ssl:key-file", TRUST, NEEDS_SSL, 0, 0},
   {"ssl:cert-file", TRUST, NEEDS_SSL, 0, 0},
   {"ssl:check-hostname", TRUST, NEEDS_SSL, 0, 0},
   {"ssl:verify-certificate", TRUST, NEEDS_SSL, 0, 0},
   {"ssl:use-sni", TRUST, NEEDS_SSL, 0, 0},
   {"ssl:priority", TRUST, NEEDS_SSL, 0, 0},
   {"ssl:ca-path", TRUST, NEEDS_OPENSSL, 0, 0},
   {"ssl:crl-path", TRUST, NEEDS_OPENSSL, 0, 0},

   {"log:enabled", TRUST, 0, 0, 0},
   {"log:level", TRUST, 0, 0, 0},
   {"log:show-time", TRUST, 0, 0, 0},
   {"log:show-pid", TRUST, 0, 0, 0},
   {"log:show-ctx", TRUST, 0, 0, 0},
   {"log:file", TRUST, 0, 0, 0},
   {"log:max-size", TRUST, 0, 0, 0},
   {"log:prefix-recv", TRUST, 0, 0, 0},
   {"log:prefix-send", TRUST, 0, 0, 0},
   {"log:prefix-note", TRUST, 0, 0, 0},
   {"log:prefix-error", TRUST, 0, 0, 0},

   {"bmk:auto-sync", TRUST, 0, 0, 0},
   {"bmk:save-passwords", TRUST, 0, 0, 0},

   {"cmd:default-protocol", PLAIN, 0, 0, 0},
   {"cmd:long-running", PLAIN, 0, 0, 0},
   {"cmd:remote-completion", PLAIN, 0, 0, 0},
   {"cmd:prompt", PLAIN, 0, 0, 0},
   {"cmd:default-title", PLAIN, 0, 0, 0},
   {"cmd:ls-default", PLAIN, 0, 0, 0},
   {"cmd:csh-history", PLAIN, 0, 0, 0},
   {"cmd:verify-path", PLAIN, 0, 0, 0},
   {"cmd:verify-path-cached", PLAIN, 0, 0, 0},
   {"cmd:verify-host", PLAIN, 0, 0, 0},
   {"cmd:at-exit", HOST, 0, 0, 0},
   {"cmd:at-exit-bg", HOST, 0, 0, 0},
   {"cmd:at-exit-fg", HOST, 0, 0, 0},
   {"cmd:at-background", HOST, 0, 0, 0},
   {"cmd:at-terminate", HOST, 0, 0, 0},
   {"cmd:at-finish", HOST, 0, 0, 0},
   {"cmd:at-queue-finish", HOST, 0, 0, 0},
   {"cmd:fail-exit", TRUST, 0, 0, 0},
   {"cmd:verbose", PLAIN, 0, 0, 0},
   {"cmd:interactive", PLAIN, 0, 0, 0},
   {"cmd:show-status", PLAIN, 0, 0, 0},
   {"cmd:move-background", PLAIN, 0, 0, 0},
   {"cmd:move-background-detach", PLAIN, 0, 0, 0},
   {"cmd:set-term-status", PLAIN, 0, 0, 0},
   {"cmd:term-status", PLAIN, 0, 0, 0},
   {"cmd:trace", TRUST, 0, 0, 0},
   {"cmd:parallel", PLAIN, 0, 0, 0},
   {"cmd:queue-parallel", PLAIN, 0, 0, 0},
   {"cmd:cls-exact-time", PLAIN, 0, 0, 0},
   {"cmd:nullglob", PLAIN, 0, 0, 0},
   {"cmd:cls-default", PLAIN, 0, 0, 0},
   {"cmd:cls-completion-default", PLAIN, 0, 0, 0},
   {"cmd:time-style", PLAIN, 0, 0, 0},
   {"cmd:status-interval", PLAIN, 0, 0, 0},
   {"cmd:save-cwd-history", PLAIN, IN_PROGRAM, 0, 0},
   {"cmd:save-rl-history", PLAIN, IN_PROGRAM, 0, 0},
   {"cmd:stifle-rl-history", PLAIN, IN_PROGRAM, 0, 0},

   {"cache:cache-empty-listings", PLAIN, 0, 0, 0},
   {"cache:enable", PLAIN, 0, 0, 0},
   {"cache:expire", PLAIN, 0, 0, 0},
   {"cache:expire-negative", PLAIN, 0, 0, 0},
   {"cache:size", PLAIN, 0, 0, 0},

   {"color:dir-colors", PLAIN, 0, 0, 0},
   {"color:use-color", PLAIN, 0, 0, 0},

   {"module:path", HOST, 0, 0, 0},

   {"pget:save-status", PLAIN, 0, 0, 0},
   {"pget:default-n", PLAIN, 0, 0, 0},
   {"pget:min-chunk-size", PLAIN, 0, 0, 0},

   {"torrent:port-range", PLAIN, IN_TORRENT, 0, 0},
   {"torrent:max-peers", PLAIN, IN_TORRENT, 0, 0},
   {"torrent:save-metadata", PLAIN, IN_TORRENT, 0, 0},
   {"torrent:stop-min-ppr", PLAIN, IN_TORRENT, 0, 0},
   {"torrent:stop-on-ratio", PLAIN, IN_TORRENT, 0, 0},
   {"torrent:seed-max-time", PLAIN, IN_TORRENT, 0, 0},
   {"torrent:seed-min-peers", PLAIN, IN_TORRENT, 0, 0},
   {"torrent:ip", PLAIN, IN_TORRENT, 0, 0},
   {"torrent:retracker", CLOSED, IN_TORRENT, 0, 0},
   {"torrent:use-dht", PLAIN, IN_TORRENT, 0, 0},
   {"torrent:timeout", PLAIN, IN_TORRENT, 0, 0},
   {"torrent:ipv6", PLAIN, IN_TORRENT | NEEDS_INET6, 0, 0},
};

const int kSettingRuleCount = static_cast<int>(sizeof(kSettingRules) / sizeof(kSettingRules[0]));

// The names under "api:" come with the transport: closed as a whole.
const ApiSettingRule kApiRule = {"api:", API_SETTING_CLOSED, 0, 0, 0};

} // namespace

// The bounds of one local path check.
static const int kMaxLocalComponents = 256;
static const int kMaxLocalLinks = 40;

static bool is_ascii_alnum_char(char c)
{
   return (c >= 'a' && c <= 'z')
       || (c >= 'A' && c <= 'Z')
       || (c >= '0' && c <= '9');
}

static char ascii_to_lower(char c)
{
   if(c >= 'A' && c <= 'Z')
      return static_cast<char>(c + ('a' - 'A'));
   return c;
}

unsigned long ApiPolicy::walk_syscalls = 0;

ApiPolicy::ApiPolicy()
   : sealed(false),
     allow_login_routing(false),
     allow_tls_trust_mutation(false),
     allow_host_exec(false)
{
   static const char *const kDefaultProtocols[] = {
      "ftp", "ftps", "http", "https", "hftp", "sftp", "fish", "file"
   };
   for(size_t i = 0; i < sizeof(kDefaultProtocols) / sizeof(kDefaultProtocols[0]); i++)
      allowed_protocols.Append(kDefaultProtocols[i]);
}

ApiPolicy::~ApiPolicy()
{
}

void ApiPolicy::Seal()
{
   sealed = true;
}

ApiStatus ApiPolicy::SetAllowTlsTrustMutation(bool allow)
{
   if(sealed)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "cannot modify sealed policy", "allow_tls_trust_mutation");
   allow_tls_trust_mutation = allow;
   return ApiStatus::Ok();
}

ApiStatus ApiPolicy::SetAllowHostExec(bool allow)
{
   if(sealed)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "cannot modify sealed policy", "allow_host_exec");
   allow_host_exec = allow;
   return ApiStatus::Ok();
}

ApiStatus ApiPolicy::SetAllowLoginRouting(bool allow)
{
   if(sealed)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "cannot modify sealed policy", "allow_login_routing");
   allow_login_routing = allow;
   return ApiStatus::Ok();
}

ApiStatus ApiPolicy::ClearAllowedLocalDirs()
{
   if(sealed)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "cannot modify sealed policy", "allowed_local_dirs");
   allowed_local_dirs.Empty();
   dir_names.Empty();
   dir_name_targets.Empty();
   name_places.Empty();
   return ApiStatus::Ok();
}

static bool path_is_within(const char *canonical, size_t clen, const char *dir)
{
   if(!dir || !*dir)
      return false;
   if(strcmp(dir, "/") == 0)
      return canonical[0] == '/';
   size_t dlen = strlen(dir);
   return strcmp(canonical, dir) == 0
       || (clen > dlen && strncmp(canonical, dir, dlen) == 0 && canonical[dlen] == '/');
}

static bool path_is_within(const char *canonical, const char *dir)
{
   return path_is_within(canonical, strlen(canonical), dir);
}

// Takes the next component off `p`; false when there is none.
static bool take_component(const char *&p, xstring &name)
{
   while(*p == '/')
      p++;
   if(!*p)
      return false;
   const size_t len = strcspn(p, "/");
   name.nset(p, static_cast<int>(len));
   p += len;
   return true;
}

static bool has_component(const char *p)
{
   while(*p == '/')
      p++;
   return *p != 0;
}

// As take_component(), "." not counted.
static bool take_name(const char *&p, xstring &name)
{
   while(take_component(p, name))
      if(strcmp(name, ".") != 0)
         return true;
   return false;
}

static int count_names(const char *p)
{
   int n = 0;
   xstring name;
   while(take_name(p, name))
      n++;
   return n;
}

// `abs_path` with ".", ".." and repeated '/' removed, as text only.
static void normalize_path(const char *abs_path, xstring &out)
{
   out.set("");
   xstring name;
   while(take_name(abs_path, name)) {
      if(!strcmp(name, "..")) {
         const char *slash = strrchr(out, '/');
         out.truncate(slash ? static_cast<size_t>(slash - out.get()) : 0);
      } else {
         out.append('/').append(name);
      }
   }
   if(!out.length())
      out.set("/");
}

// What follows the names of `prefix` (a normalised absolute path) at the start of
// `path`, or 0 when `path` does not begin with them.
static const char *path_after(const char *path, const char *prefix)
{
   xstring want, name;
   while(take_name(prefix, want))
      if(!take_name(path, name) || strcmp(name, want) != 0)
         return 0;
   return path;
}

// A relative path is read from the process's directory, as lftp reads it.
static bool make_absolute(const char *path, xstring &out)
{
   if(path[0] == '/') {
      out.set(path);
      return true;
   }
   xstring_c cwd;
   cwd.set_allocated(xgetcwd());
   if(!cwd)
      return false;
   out.setf("%s/%s", cwd.get(), path);
   return true;
}

// Follows `abs_path` one component at a time and adds to `links` where each
// link met is: the real directory and the name. `out` is where the path ends: the
// real path of what is there, with the rest appended as text. False when a link
// cannot be read, or after 40 of them.
static bool resolve_place(const char *abs_path, xstring &out, StringSet &links)
{
   xstring rest(abs_path), real(""), name, next;
   const char *p = rest.get();
   int count = 0;
   while(take_name(p, name)) {
      if(!strcmp(name, "..")) {
         const char *slash = strrchr(real, '/');
         real.truncate(slash ? static_cast<size_t>(slash - real.get()) : 0);
         continue;
      }
      next.setf("%s/%s", real.get(), name.get());
      struct stat st;
      if(lstat(next, &st) != 0) {
         next.append(p);
         normalize_path(next, out);
         return true;
      }
      if(!S_ISLNK(st.st_mode)) {
         real.set(next);
         continue;
      }
      links.Append(next);
      char target[4096];
      const ssize_t len = ++count > kMaxLocalLinks ? -1 : readlink(next, target, sizeof(target));
      if(len <= 0 || len >= static_cast<ssize_t>(sizeof(target)))
         return false;
      target[len] = 0;
      if(target[0] == '/')
         real.set("");
      xstring longer(target);
      longer.append(p);
      rest.set(longer);
      p = rest.get();
   }
   out.set(real.length() ? real.get() : "/");
   return true;
}

static void add_place(const char *path, StringSet &places)
{
   xstring abs_path;
   if(make_absolute(path, abs_path))
      places.Append(abs_path);
}

// lftp's directories below a home, as get_lftp_home_nocreate() and
// get_lftp_dir() name them.
static void add_lftp_places(const char *home, StringSet &trees)
{
   static const char *const below[] = { ".lftp", ".config/lftp", ".local/share/lftp", ".cache/lftp" };
   for(size_t i = 0; i < sizeof(below) / sizeof(below[0]); i++) {
      xstring path;
      path.setf("%s/%s", home, below[i]);
      add_place(path, trees);
   }
}

static void add_home(const char *home, StringSet &homes, StringSet &trees)
{
   homes.Append(home);
   xstring ssh;
   ssh.setf("%s/.ssh", home);
   trees.Append(ssh);
}

void ApiPolicy::ForbiddenLocalDirs(StringSet &homes, StringSet &trees)
{
   // $HOME and the password database's home both count.
   const char *env_home = getenv("HOME");
   if(env_home) {
      if(env_home[0] == '/')
         add_home(env_home, homes, trees);
      add_lftp_places(env_home, trees);   // lftp uses an empty or relative one too
   }
   const struct passwd *pw = getpwuid(getuid());
   if(pw && pw->pw_dir) {
      const xstring pw_home(pw->pw_dir);
      if(pw_home.get()[0] == '/')
         add_home(pw_home, homes, trees);
      add_lftp_places(pw_home, trees);   // lftp uses an empty or relative one too
   }

   const char *lftp_home = getenv("LFTP_HOME");
   if(lftp_home && *lftp_home)
      add_place(lftp_home, trees);
   static const char *const xdg[] = { "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME" };
   for(size_t i = 0; i < sizeof(xdg) / sizeof(xdg[0]); i++) {
      const char *value = getenv(xdg[i]);
      if(value) {
         xstring path;
         path.setf("%s/lftp", value);
         add_place(path, trees);
      }
   }

   trees.Append(SYSCONFDIR);
   trees.Append("/proc");
   trees.Append("/sys");
   trees.Append("/dev");
}

// Why a folder, given as `text` (absolute, normalised) with the real path
// `real`, cannot be allowed; 0 when it can. It cannot when it is a home or above
// one, or is, holds or lies in another refused place, each place counting by its
// text and by where it leads; nor when it is or holds a link which a place goes
// through, or when where a place leads is not known. The text names no path.
static const char *folder_refusal(const char *text, const char *real)
{
   static const char refused[] =
      "this directory cannot be allowed: it is or holds a home directory, or it is, holds or lies in a directory"
      " of logins, lftp's own files or system files";
   const char *const folder[2] = { text, real };
   StringSet homes, trees;
   ApiPolicy::ForbiddenLocalDirs(homes, trees);
   for(int pass = 0; pass < 2; pass++) {
      const StringSet &places = pass ? trees : homes;
      for(int i = 0; i < places.Count(); i++) {
         xstring as_text, as_real;
         StringSet links;
         normalize_path(places[i], as_text);
         if(!resolve_place(places[i], as_real, links))
            return "no local directory can be allowed: where a home directory, or a directory of logins, lftp's own"
                   " files or system files, leads cannot be followed (too many links, or one cannot be read)";
         const char *const place[2] = { as_text, as_real };
         for(int f = 0; f < 2; f++) {
            for(int k = 0; k < 2; k++) {
               if(path_is_within(place[k], folder[f]) || (pass && path_is_within(folder[f], place[k])))
                  return refused;
            }
            // nothing lies below a link: only holding it counts
            for(int l = 0; l < links.Count(); l++)
               if(path_is_within(links[l], folder[f]))
                  return refused;
         }
      }
   }
   return !strcmp(text, "/") || !strcmp(real, "/") ? refused : 0;
}

ApiStatus ApiPolicy::NoLocalDirError(const char *field)
{
   return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED,
      "no local directory is allowed; the program adds one with lftp_api_policy_add_allowed_local_dir", field);
}

ApiStatus ApiPolicy::AddAllowedLocalDir(const char *dir_path)
{
   if(sealed)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "cannot modify sealed policy", "allowed_local_dirs");
   if(!dir_path || !*dir_path)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "directory path is empty", "dir_path");

   char *canon = realpath(dir_path, 0);
   if(!canon) {
      return ApiStatus::Error(
         LFTP_API_ERR_INVALID_ARGUMENT,
         "allowed local directory does not exist or cannot be resolved",
         "dir_path",
         errno);
   }

   struct stat st;
   int err = 0;
   if(stat(canon, &st) != 0)
      err = errno;
   else if(!S_ISDIR(st.st_mode))
      err = ENOTDIR;
   if(err != 0) {
      free(canon);
      return ApiStatus::Error(
         LFTP_API_ERR_INVALID_ARGUMENT,
         "allowed local path is not a directory",
         "dir_path",
         err);
   }

   xstring given, text;
   if(!make_absolute(dir_path, given)) {
      const int cwd_errno = errno;
      free(canon);
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "failed to resolve current working directory", "dir_path",
                              cwd_errno);
   }
   normalize_path(given, text);
   const char *refusal = folder_refusal(text, canon);
   if(refusal) {
      free(canon);
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, refusal, "dir_path");
   }

   // The text given stays a name of the folder, unless it depends on the
   // process's directory or on where a ".." leads.
   if(dir_path[0] == '/' && !fs_has_dotdot_component(dir_path) && strcmp(text, canon) != 0)
      AddDirName(text, canon);

   for(int i = 0; i < allowed_local_dirs.Count(); i++) {
      if(strcmp(allowed_local_dirs[i], canon) == 0) {
         free(canon);
         return ApiStatus::Ok();
      }
   }

   allowed_local_dirs.Append(canon);
   free(canon);
   return ApiStatus::Ok();
}

// `name` is the absolute, normalised text a folder was added by. The real
// directory which holds its last component, with that component, is a name too:
// it is where the link is, however the directory above it was spelled.
void ApiPolicy::AddDirName(const char *name, const char *canonical)
{
   xstring place;
   const char *slash = strrchr(name, '/');
   xstring above;
   above.nset(name, slash == name ? 1 : static_cast<int>(slash - name));
   char *real = realpath(above, 0);
   if(real) {
      xstring joined(real);
      free(real);
      joined.append(slash);
      normalize_path(joined, place);
   } else {
      place.set(name);
   }

   const char *const names[2] = { name, place };
   const int count = !strcmp(place, canonical) || !strcmp(place, name) ? 1 : 2;
   for(int n = 0; n < count; n++) {
      bool known = false;
      for(int i = 0; i < dir_names.Count(); i++)
         known = known || (!strcmp(dir_names[i], names[n]) && !strcmp(dir_name_targets[i], canonical));
      if(!known) {
         dir_names.Append(names[n]);
         dir_name_targets.Append(canonical);
      }
   }
   // A link at the place is not to be changed; a place which is the folder's
   // own real path is covered as the folder.
   if(strcmp(place, canonical) != 0)
      name_places.Append(place);
}

const char *ApiPolicy::FolderOfName(const char *abs_path) const
{
   xstring text;
   normalize_path(abs_path, text);
   for(int i = dir_names.Count() - 1; i >= 0; i--)
      if(!strcmp(dir_names[i], text))
         return dir_name_targets[i];
   return 0;
}

int ApiPolicy::UnchangeableCount() const
{
   return allowed_local_dirs.Count() + name_places.Count();
}

const char *ApiPolicy::UnchangeableAt(int index) const
{
   const int dirs = allowed_local_dirs.Count();
   if(index < dirs)
      return AllowedLocalDirAt(index);
   index -= dirs;
   return index < name_places.Count() ? name_places[index] : 0;
}

const char *ApiPolicy::FirstAllowedLocalDir() const
{
   return allowed_local_dirs.Count() > 0 ? allowed_local_dirs[0] : 0;
}

int ApiPolicy::AllowedLocalDirCount() const
{
   return allowed_local_dirs.Count();
}

const char *ApiPolicy::AllowedLocalDirAt(int index) const
{
   return index >= 0 && index < allowed_local_dirs.Count() ? allowed_local_dirs[index] : 0;
}

ApiStatus ApiPolicy::ClearAllowedProtocols()
{
   if(sealed)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "cannot modify sealed policy", "allowed_protocols");
   allowed_protocols.Empty();
   return ApiStatus::Ok();
}

ApiStatus ApiPolicy::AddAllowedProtocol(const char *proto)
{
   if(sealed)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "cannot modify sealed policy", "allowed_protocols");
   if(!proto || !*proto)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "protocol name is empty", "proto");

   char norm[33];
   size_t len = 0;
   for(const char *p = proto; *p; p++) {
      if(!is_ascii_alnum_char(*p)) {
         return ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            "protocol name must contain only ASCII alphanumeric characters",
            "proto");
      }
      if(len >= 32) {
         return ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            "protocol name exceeds maximum length",
            "proto");
      }
      norm[len++] = ascii_to_lower(*p);
   }
   norm[len] = '\0';

   for(int i = 0; i < allowed_protocols.Count(); i++) {
      if(strcmp(allowed_protocols[i], norm) == 0)
         return ApiStatus::Ok();
   }

   allowed_protocols.Append(norm);
   return ApiStatus::Ok();
}

ApiStatus ApiPolicy::CheckProtocol(const char *proto) const
{
   if(!proto || !*proto)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "protocol name is empty", "proto");

   for(const char *p = proto; *p; p++) {
      if(!is_ascii_alnum_char(*p)) {
         return ApiStatus::Error(
            LFTP_API_ERR_POLICY_DENIED,
            "protocol is not allowed by policy",
            "proto");
      }
   }

   size_t len = strlen(proto);
   if(len > 32) {
      return ApiStatus::Error(
         LFTP_API_ERR_INVALID_ARGUMENT,
         "protocol name exceeds maximum length",
         "proto");
   }

   char norm[33];
   for(size_t i = 0; i < len; i++)
      norm[i] = ascii_to_lower(proto[i]);
   norm[len] = '\0';

   for(int i = 0; i < allowed_protocols.Count(); i++) {
      if(strcmp(allowed_protocols[i], norm) == 0)
         return ApiStatus::Ok();
   }

   return ApiStatus::Error(
      LFTP_API_ERR_POLICY_DENIED,
      "protocol is not allowed by policy",
      "proto");
}

int ApiPolicy::SettingRuleCount()
{
   return kSettingRuleCount;
}

const ApiSettingRule *ApiPolicy::SettingRuleAt(int index)
{
   return (index >= 0 && index < kSettingRuleCount) ? &kSettingRules[index] : 0;
}

const ApiSettingRule *ApiPolicy::FindSettingRule(const char *canonical_name)
{
   if(!canonical_name)
      return 0;
   if(strncmp(canonical_name, "api:", 4) == 0)
      return &kApiRule;
   for(int i = 0; i < kSettingRuleCount; i++) {
      if(strcmp(canonical_name, kSettingRules[i].name) == 0)
         return &kSettingRules[i];
   }
   return 0;
}

lftp_api_tier_t ApiPolicy::ClassifySetting(const char *canonical_name)
{
   const ApiSettingRule *rule = FindSettingRule(canonical_name);
   if(!rule)
      return LFTP_API_TIER_3_HOST_EXEC;
   switch(rule->cls) {
   case API_SETTING_PLAIN:
      return LFTP_API_TIER_1_SAFE;
   case API_SETTING_ROUTING:
   case API_SETTING_TRUST:
   case API_SETTING_CLOSED:
      return LFTP_API_TIER_2_SENSITIVE_FS_TLS;
   case API_SETTING_HOST:
      break;
   }
   return LFTP_API_TIER_3_HOST_EXEC;
}

bool ApiPolicy::IsSecretSetting(const char *canonical_name)
{
   if(!canonical_name)
      return false;

   if(strcmp(canonical_name, "http:authorization") == 0
   || strcmp(canonical_name, "http:cookie") == 0
   || strcmp(canonical_name, "http:set-cookies") == 0
   || strcmp(canonical_name, "ftp:acct") == 0
   || strcmp(canonical_name, "ftp:anon-pass") == 0
   || strcmp(canonical_name, "api:auth-token") == 0) {
      return true;
   }

   if(strstr(canonical_name, "token") != 0)
      return true;

   // Avoid false positives on boolean settings like "ftp:passive-mode" and "bmk:save-passwords".
   if(strcmp(canonical_name, "bmk:save-passwords") != 0
   && strstr(canonical_name, "passive") == 0
   && strstr(canonical_name, "pass") != 0) {
      return true;
   }

   return false;
}

bool ApiPolicy::IsUrlCredentialSetting(const char *canonical_name)
{
   if(!canonical_name)
      return false;

   return strcmp(canonical_name, "ftp:proxy") == 0
       || strcmp(canonical_name, "http:proxy") == 0
       || strcmp(canonical_name, "https:proxy") == 0
       || strcmp(canonical_name, "hftp:proxy") == 0;
}

static bool has_control_char(const char *s)
{
   if(!s)
      return false;
   for(; *s; s++) {
      unsigned char c = static_cast<unsigned char>(*s);
      if(c < 0x20 || c == 0x7f)
         return true;
   }
   return false;
}

ApiStatus ApiPolicy::CheckSettingAccess(const char *canonical_name) const
{
   if(!canonical_name || !*canonical_name)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "setting name is empty", "name");

   const ApiSettingRule *rule = FindSettingRule(canonical_name);
   const char *needs = 0;
   if(rule) {
      switch(rule->cls) {
      case API_SETTING_PLAIN:
         return ApiStatus::Ok();
      case API_SETTING_ROUTING:
         if(allow_login_routing)
            return ApiStatus::Ok();
         needs = "api:allow-login-routing";
         break;
      case API_SETTING_TRUST:
         if(allow_tls_trust_mutation)
            return ApiStatus::Ok();
         needs = "api:allow-tls-trust-mutation";
         break;
      case API_SETTING_HOST:
         if(allow_host_exec)
            return ApiStatus::Ok();
         needs = "api:allow-host-exec";
         break;
      case API_SETTING_CLOSED:
         break;
      }
   }
   xstring message;
   if(needs)
      message.setf("setting %s is blocked by policy: %s is off", canonical_name, needs);
   else if(rule)
      message.setf("setting %s can be changed in lftp's configuration only", canonical_name);
   else
      message.setf("setting %s is not listed by the policy and can be changed in lftp's configuration only",
                   canonical_name);
   return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, message, canonical_name);
}

// The settings which hold a login.
static bool is_login_setting(const char *canonical_name)
{
   return strcmp(canonical_name, "http:authorization") == 0
       || strcmp(canonical_name, "http:cookie") == 0
       || strcmp(canonical_name, "ftp:acct") == 0;
}

bool ApiPolicy::NeedsHostClosure(const char *canonical_name) const
{
   return !allow_login_routing && canonical_name && is_login_setting(canonical_name);
}

// Whether the closure of a login setting matches one host only. ResMgr matches a
// closure with fnmatch() against the host name. http:cookie takes
// "host;path=...;secure" instead, where an empty host matches every one
// (Http::CookieClosureMatch()). ftp:acct also takes "user@host", one user on
// one host: lftp asks for the account under that text first
// (Ftp::QueryStringWithUserAtHost()). A host holds no '@', so the last one ends
// the user.
static bool closure_names_one_host(const char *canonical_name, const char *closure)
{
   if(!closure)
      return false;
   const char *host_part = closure;
   const char *at = strcmp(canonical_name, "ftp:acct") == 0 ? strrchr(closure, '@') : 0;
   if(at) {
      xstring user;
      user.nset(closure, static_cast<int>(at - closure));
      if(at == closure || strpbrk(user.get(), "*?[\\") || has_control_char(user.get()))
         return false;
      host_part = at + 1;
   }
   xstring host(host_part);
   if(strcmp(canonical_name, "http:cookie") == 0) {
      const char *semi = strchr(host_part, ';');
      if(semi)
         host.truncate(static_cast<size_t>(semi - host_part));
   }
   // CheckHost() takes "[v6]", which fnmatch() reads as a set of characters.
   return !strpbrk(host.get(), "*?[\\") && ApiPolicy::CheckHost(host.get()).ok();
}

ApiStatus ApiPolicy::CheckSettingWrite(const char *canonical_name, const char *closure, const char *new_value) const
{
   // The class first: what is refused is not looked at any further.
   ApiStatus access = CheckSettingAccess(canonical_name);
   if(!access.ok())
      return access;

   // lftp ends a command at a newline even inside quotes, and the "set" dump and
   // "mirror --script" write values and closures unquoted. A control character in
   // either would turn a stored setting into a second command when that file is
   // sourced, so it is refused for every tier and never echoed back.
   if(has_control_char(closure) || has_control_char(new_value)) {
      return ApiStatus::Error(
         LFTP_API_ERR_INVALID_ARGUMENT,
         "setting value or closure contains a control character",
         canonical_name);
   }

   if(NeedsHostClosure(canonical_name) && !closure_names_one_host(canonical_name, closure)) {
      xstring message;
      message.setf("setting %s needs a closure which names one host, unless api:allow-login-routing is on",
                   canonical_name);
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, message, canonical_name);
   }

   // The proxy validators and users of these settings expand "bm:" and "slot:"
   // references (stored credentials, and a self-referential bookmark never
   // terminates). Refuse them by text before any ParsedURL is built.
   if(IsUrlCredentialSetting(canonical_name) && new_value) {
      const char *v = new_value;
      while(*v == ' ' || (*v >= '\t' && *v <= '\r'))
         v++;
      if(strncasecmp(v, "bm:", 3) == 0 || strncasecmp(v, "slot:", 5) == 0) {
         return ApiStatus::Error(
            LFTP_API_ERR_POLICY_DENIED,
            "bookmark and slot references are not allowed in proxy settings",
            canonical_name);
      }
   }

   if(strcmp(canonical_name, "cmd:default-protocol") == 0 && new_value) {
      if(strcasecmp(new_value, "file") == 0 || !CheckProtocol(new_value).ok()) {
         return ApiStatus::Error(
            LFTP_API_ERR_POLICY_DENIED,
            "default protocol is not allowed by policy",
            canonical_name);
      }
   }

   if(strcmp(canonical_name, "xfer:destination-directory") == 0 && new_value && *new_value) {
      // The stored string is read later by get/mirror as a URL (file:, ftp:, bm:, slot:)
      // or with "~" expanded, not as a path relative to this process. Accept only a value
      // that begins with "/" so it means the same thing as stored as it did when checked.
      if(new_value[0] != '/') {
         return ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            "destination directory must be an absolute path",
            canonical_name);
      }
      return ValidateLocalPath(new_value);
   }

   return ApiStatus::Ok();
}

static bool is_canonical_path_allowed(const char *canonical, const StringSet &allowed_dirs)
{
   if(!canonical || !*canonical)
      return false;
   size_t clen = strlen(canonical);
   for(int i = 0; i < allowed_dirs.Count(); i++) {
      if(path_is_within(canonical, clen, allowed_dirs[i]))
         return true;
   }
   return false;
}

const char *ApiPolicy::ContainingRoot(const char *canonical_path) const
{
   if(!canonical_path || !*canonical_path)
      return 0;
   size_t clen = strlen(canonical_path);
   const char *best = 0;
   size_t best_len = 0;
   for(int i = 0; i < allowed_local_dirs.Count(); i++) {
      const char *dir = allowed_local_dirs[i];
      if(!path_is_within(canonical_path, clen, dir))
         continue;
      size_t dlen = strlen(dir);
      if(!best || dlen < best_len) {
         best = dir;
         best_len = dlen;
      }
   }
   return best;
}

static bool is_strict_ancestor_of_any(const char *canonical, const StringSet &allowed_dirs)
{
   if(!canonical || !*canonical)
      return false;
   size_t clen = strlen(canonical);
   for(int i = 0; i < allowed_dirs.Count(); i++) {
      const char *dir = allowed_dirs[i];
      if(!dir || !*dir)
         continue;
      size_t dlen = strlen(dir);
      if(strcmp(canonical, "/") == 0) {
         if(dlen > 1 && dir[0] == '/')
            return true;
         continue;
      }
      if(dlen > clen && strncmp(dir, canonical, clen) == 0 && dir[clen] == '/')
         return true;
   }
   return false;
}

static ApiStatus outside_allowed_dirs_error()
{
   return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "local path is outside allowed directories", "path");
}

static ApiStatus dangling_link_error(int err)
{
   return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "dangling or unresolvable symlink in local path", "path", err);
}

// A name that could not be looked at, in the path itself or behind a link.
static ApiStatus lookup_error(bool behind_link, int err)
{
   if(behind_link)
      return dangling_link_error(err);
   const lftp_api_err_t code = (err == EACCES || err == ELOOP)
      ? LFTP_API_ERR_POLICY_DENIED
      : LFTP_API_ERR_INVALID_ARGUMENT;
   return ApiStatus::Error(code, "cannot inspect local path", "path", err);
}

static ApiStatus too_many_components_error()
{
   return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local path has too many components", "path",
                           ENAMETOOLONG);
}

// Where the walk is. With O_PATH the directory is held open and every name is
// looked up below it, as ConfinedDir does; without, by the path walked so far.
// Every system call is counted.
class WalkCursor {
   xstring dir;   // the real path walked, "" for "/"
#ifdef LFTP_API_WALK_BY_FD
   int fd;

   int Open()
   {
      if(fd >= 0)
         return 0;
      ApiPolicy::walk_syscalls++;
      fd = open("/", O_DIRECTORY | O_CLOEXEC | O_PATH);
      return fd < 0 ? errno : 0;
   }
   void Replace(int next)
   {
      if(fd >= 0) {
         ApiPolicy::walk_syscalls++;
         close(fd);
      }
      fd = next;
   }
#endif

   WalkCursor(const WalkCursor &);
   WalkCursor &operator=(const WalkCursor &);

   void Pop()
   {
      const char *slash = strrchr(dir, '/');
      dir.truncate(slash ? static_cast<size_t>(slash - dir.get()) : 0);
   }

public:
#ifdef LFTP_API_WALK_BY_FD
   WalkCursor() : dir(""), fd(-1) {}
   ~WalkCursor() { Replace(-1); }
#else
   WalkCursor() : dir("") {}
#endif

   const char *Dir() const { return dir.get(); }
   void ToRoot()
   {
      dir.truncate(0);
#ifdef LFTP_API_WALK_BY_FD
      Replace(-1);
#endif
   }

   // Each returns 0 or an errno value. Stat() and ReadLink() follow no link.
   int Stat(const char *name, struct stat *st)
   {
#ifdef LFTP_API_WALK_BY_FD
      const int err = Open();
      if(err)
         return err;
      ApiPolicy::walk_syscalls++;
      return fstatat(fd, name, st, AT_SYMLINK_NOFOLLOW) == 0 ? 0 : errno;
#else
      xstring path;
      path.setf("%s/%s", dir.get(), name);
      ApiPolicy::walk_syscalls++;
      return lstat(path, st) == 0 ? 0 : errno;
#endif
   }
   int ReadLink(const char *name, char *buf, size_t size, ssize_t *len)
   {
      ApiPolicy::walk_syscalls++;
#ifdef LFTP_API_WALK_BY_FD
      *len = readlinkat(fd, name, buf, size);
#else
      xstring path;
      path.setf("%s/%s", dir.get(), name);
      *len = readlink(path, buf, size);
#endif
      return *len < 0 ? errno : 0;
   }
   // Into the directory `name`, which Stat() has seen.
   int Enter(const char *name)
   {
#ifdef LFTP_API_WALK_BY_FD
      int err = 0;
      ApiPolicy::walk_syscalls++;
      const int next = fs_open_dir_step(fd, name, O_PATH, &err);
      if(next < 0) {
         if(err != ENOENT)
            ApiPolicy::walk_syscalls++;   // it looks at the name again
         return err;
      }
      Replace(next);
#endif
      dir.append('/').append(name);
      return 0;
   }
   // To the directory above, for a ".." in a link's target.
   int Parent()
   {
      if(!dir.length())
         return 0;
#ifdef LFTP_API_WALK_BY_FD
      if(fd < 0)   // only at "/", which was just answered
         return 0;
      ApiPolicy::walk_syscalls++;
      const int next = openat(fd, "..", O_DIRECTORY | O_CLOEXEC | O_PATH);
      if(next < 0)
         return errno;
      Replace(next);
#endif
      Pop();
      return 0;
   }
};

// The longest text that a folder was added by and that `abs_path` begins with is
// replaced by the folder's real path.
void ApiPolicy::RewriteDirName(const char *abs_path, xstring &out) const
{
   const char *rest = 0;
   const char *target = 0;
   size_t best_len = 0;
   for(int i = 0; i < dir_names.Count(); i++) {
      const size_t len = strlen(dir_names[i]);
      const char *after = len >= best_len ? path_after(abs_path, dir_names[i]) : 0;
      if(after) {
         rest = after;
         target = dir_name_targets[i];
         best_len = len;
      }
   }
   if(!target) {
      out.set(abs_path);
      return;
   }
   out.set(target);
   out.append(rest);
}

bool ApiPolicy::IsAllowedDirName(const char *abs_path, const char *canonical) const
{
   xstring text, real;
   normalize_path(abs_path, text);
   RewriteDirName(text, real);
   if(strcmp(real, canonical) != 0)
      return false;
   for(int i = 0; i < allowed_local_dirs.Count(); i++)
      if(!strcmp(allowed_local_dirs[i], canonical))
         return true;
   return false;
}

// The real path of `path` (absolute, normalised, rewritten), looking only at
// names which lie in an allowed directory or on the way to one: every other name
// is outside, whatever is or is not there. A link counts only inside a folder.
// Where a name of a folder is reached, it means the folder, whatever is there.
ApiStatus ApiPolicy::WalkLocalPath(const char *path, xstring &canonical) const
{
   int names = count_names(path);
   if(names > kMaxLocalComponents)
      return too_many_components_error();

   // What is left of the link targets met comes before what is left of the path.
   xstring link("");
   const char *in_link = link.get();
   const char *typed = path;
   int links = 0;
   WalkCursor at;
   xstring name, child;
   canonical.set("");
   for(;;) {
      const bool behind_link = has_component(in_link);
      if(!take_component(behind_link ? in_link : typed, name))
         break;
      if(!strcmp(name, "."))
         continue;
      if(!strcmp(name, "..")) {   // only a link's target has one
         const int err = at.Parent();
         if(err)
            return lookup_error(true, err);
         continue;
      }
      child.setf("%s/%s", at.Dir(), name.get());
      const char *folder = HasFolderNames() ? FolderOfName(child) : 0;
      if(folder) {   // taken as a link to the folder
         if(++links > kMaxLocalLinks)
            return dangling_link_error(ELOOP);
         names += count_names(folder);
         if(names > kMaxLocalComponents)
            return too_many_components_error();
         xstring next(folder);
         next.append('/').append(in_link);
         link.set(next);
         in_link = link.get();
         at.ToRoot();
         continue;
      }
      const bool inside = is_canonical_path_allowed(child, allowed_local_dirs);
      if(!inside && !is_strict_ancestor_of_any(child, allowed_local_dirs))
         return outside_allowed_dirs_error();

      struct stat st;
      int err = at.Stat(name, &st);
      if(err == ENOENT && !behind_link) {   // the rest is not there yet
         canonical.set(child);
         canonical.append(typed);
         break;
      }
      if(err)
         return lookup_error(behind_link, err);

      if(S_ISLNK(st.st_mode)) {
         if(!inside)
            return outside_allowed_dirs_error();
         if(++links > kMaxLocalLinks)
            return dangling_link_error(ELOOP);
         char target[4096];
         ssize_t len = 0;
         err = at.ReadLink(name, target, sizeof(target), &len);
         if(err)
            return dangling_link_error(err);
         if(len == 0)
            return dangling_link_error(ENOENT);
         if(len >= static_cast<ssize_t>(sizeof(target)))
            return dangling_link_error(ENAMETOOLONG);
         target[len] = 0;
         xstring next;
         if(target[0] == '/') {
            RewriteDirName(target, next);
            at.ToRoot();
         } else {
            next.set(target);
         }
         names += count_names(next);
         if(names > kMaxLocalComponents)
            return too_many_components_error();
         if(target[len - 1] == '/')
            next.append("/.");   // it names a directory
         next.append('/').append(in_link);
         link.set(next);
         in_link = link.get();
         continue;
      }

      const bool more = has_component(in_link) || has_component(typed);
      if(!more) {
         canonical.set(child);
         break;
      }
      if(!S_ISDIR(st.st_mode)) {
         if(!inside)
            return outside_allowed_dirs_error();
         if(has_component(in_link))
            return dangling_link_error(ENOTDIR);
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "non-directory component in local path", "path",
                                 ENOTDIR);
      }
      err = at.Enter(name);
      if(err)
         return lookup_error(behind_link, err);
   }

   if(!canonical.length())
      canonical.set(*at.Dir() ? at.Dir() : "/");
   if(!is_canonical_path_allowed(canonical, allowed_local_dirs))
      return outside_allowed_dirs_error();
   return ApiStatus::Ok();
}

ApiStatus ApiPolicy::ValidateLocalPath(const char *input_path, xstring_c *canonical_out) const
{
   if(!input_path || !*input_path)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local path is empty", "path");
   if(allowed_local_dirs.Count() == 0)
      return NoLocalDirError("path");

   if(fs_has_dotdot_component(input_path))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "parent directory traversal is not allowed", "path");

   xstring abs_raw;
   if(input_path[0] == '/') {
      abs_raw.set(input_path);
   } else {
      xstring_c cwd;
      cwd.set_allocated(xgetcwd());
      if(!cwd)
         return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "failed to resolve current working directory", "path", errno);
      if(fs_has_dotdot_component(cwd))
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "parent directory traversal is not allowed", "path");
      if(cwd.last_char() == '/')
         abs_raw.setf("%s%s", cwd.get(), input_path);
      else
         abs_raw.setf("%s/%s", cwd.get(), input_path);
   }

   if(abs_raw.length() > 65535)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local path exceeds maximum length", "path", ENAMETOOLONG);

   xstring text, path;
   normalize_path(abs_raw, text);
   RewriteDirName(text, path);
   xstring canonical;
   const ApiStatus st = WalkLocalPath(path, canonical);
   if(!st.ok())
      return st;

   if(canonical_out)
      canonical_out->set(canonical.get());

   return ApiStatus::Ok();
}

static ApiStatus bad_host()
{
   return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "host name is not allowed", "host");
}

static bool is_host_name_char(char c)
{
   unsigned char uc = static_cast<unsigned char>(c);
   return is_ascii_alnum_char(c) || c == '.' || c == '-' || c == '_' || uc >= 0x80;
}

static bool is_hex_char(char c)
{
   return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

ApiStatus ApiPolicy::CheckHost(const char *host)
{
   if(!host || !*host)
      return bad_host();

   xstring h(host);
   if(host[0] == '[') {
      size_t len = strlen(host);
      if(len < 3 || host[len - 1] != ']')
         return bad_host();
      h.nset(host + 1, static_cast<int>(len - 2));
   }
   const char *s = h.get();

   if(strchr(s, ':')) {
      // IPv6 literal with an optional %zone
      const char *pct = strchr(s, '%');
      size_t addr_len = pct ? static_cast<size_t>(pct - s) : strlen(s);
      if(addr_len == 0)
         return bad_host();
      for(size_t i = 0; i < addr_len; i++) {
         if(!(is_hex_char(s[i]) || s[i] == ':' || s[i] == '.'))
            return bad_host();
      }
      if(pct) {
         if(!pct[1])
            return bad_host();
         for(const char *z = pct + 1; *z; z++) {
            if(!(is_ascii_alnum_char(*z) || *z == '.' || *z == '_' || *z == '-'))
               return bad_host();
         }
      }
      return ApiStatus::Ok();
   }

   if(s[0] == '-' || host[0] == '[')
      return bad_host();
   for(const char *p = s; *p; p++) {
      if(!is_host_name_char(*p))
         return bad_host();
   }
   return ApiStatus::Ok();
}

static bool is_scheme_start_char(char c)
{
   return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_scheme_body_char(char c)
{
   return is_scheme_start_char(c)
       || (c >= '0' && c <= '9')
       || c == '+' || c == '-' || c == '.';
}

static bool is_url_text_break(char c)
{
   unsigned char uc = static_cast<unsigned char>(c);
   return uc <= 0x20 || uc == 0x7f;
}

static bool starts_with_scheme_slashes(const char *s, size_t len)
{
   if(len < 4 || !is_scheme_start_char(s[0]))
      return false;
   size_t j = 1;
   while(j < len && is_scheme_body_char(s[j]))
      j++;
   return j + 3 <= len && s[j] == ':' && s[j + 1] == '/' && s[j + 2] == '/';
}

static bool is_numeric_port(const char *s, size_t len)
{
   for(size_t k = 0; k < len; k++) {
      if(s[k] < '0' || s[k] > '9')
         return false;
   }
   return true;
}

// The address has two colons or more and may have a %zone.
bool ApiPolicy::IsIpv6Authority(const char *s, size_t len)
{
   if(len < 1 || s[0] != '[')
      return false;
   size_t i = 1;
   int colons = 0;
   for(; i < len && (is_hex_char(s[i]) || s[i] == ':' || s[i] == '.'); i++)
      colons += (s[i] == ':');
   if(i < len && s[i] == '%') {
      for(i++; i < len && (is_ascii_alnum_char(s[i]) || s[i] == '.' || s[i] == '_' || s[i] == '-'); i++)
         ;
   }
   if(colons < 2 || i >= len || s[i] != ']')
      return false;
   i++;
   return i == len || (s[i] == ':' && is_numeric_port(s + i + 1, len - i - 1));
}

// Scans `n` bytes of `s` for "scheme://" occurrences and masks any password in
// their authority. The authority ends only at '/' (as ParsedURL does) or, when
// stop_at_break is set, at whitespace/control characters; '#', '?', ';', quotes
// and brackets are valid password bytes. The password ends at the last '@'.
// Without credentials only "scheme://" is emitted and scanning resumes at the
// authority start, so nested and adjacent URLs are still found. Raw text keeps
// the older exemption for an IPv6 address. `encoded` (url::encode()d) text has
// none: there the brackets and the '%' look the same as such bytes in a
// password.
static void redact_scheme_urls(const char *s, size_t n, bool stop_at_break, xstring &out, bool encoded = false)
{
   size_t i = 0;
   // No '@' from the start of the last search for one up to here. auth_end never
   // goes back, so the URLs of one token do not search it again.
   size_t no_at_before = 0;
   while(i < n) {
      if(!is_scheme_start_char(s[i])) {
         out.append(s[i]);
         i++;
         continue;
      }
      size_t j = i + 1;
      while(j < n && is_scheme_body_char(s[j]))
         j++;
      if(!(j + 3 <= n && s[j] == ':' && s[j + 1] == '/' && s[j + 2] == '/')) {
         out.append(s + i, j - i);
         i = j;
         continue;
      }

      size_t auth_start = j + 3;
      size_t auth_end = auth_start;
      while(auth_end < n && s[auth_end] != '/'
      && !(stop_at_break && is_url_text_break(s[auth_end])))
         auth_end++;

      size_t at_idx = auth_end;
      for(size_t k = auth_start; k < auth_end; k++) {
         if(s[k] == '@')
            at_idx = k;
      }
      if(at_idx == auth_end
      && (encoded || !ApiPolicy::IsIpv6Authority(s + auth_start, auth_end - auth_start))) {
         // A raw '/' inside the password ends the authority early: mask through
         // a later '@' when the text after the first ':' is not a numeric port.
         size_t colon = auth_start;
         while(colon < auth_end && s[colon] != ':')
            colon++;
         if(colon < auth_end && !is_numeric_port(s + colon + 1, auth_end - colon - 1)
         && auth_end >= no_at_before) {
            size_t tok_end = auth_end;
            while(tok_end < n && !(stop_at_break && is_url_text_break(s[tok_end])))
               tok_end++;
            size_t last_at = tok_end;
            for(size_t k = auth_end; k < tok_end; k++) {
               if(s[k] == '@')
                  last_at = k;
            }
            if(last_at < tok_end) {
               out.append(s + i, colon + 1 - i);
               out.append("***", 3);
               i = last_at;
               continue;
            }
            no_at_before = tok_end;
         }
      }
      size_t pw_colon_idx = at_idx;
      if(at_idx < auth_end) {
         for(size_t k = auth_start; k < at_idx; k++) {
            if(s[k] == ':') {
               pw_colon_idx = k;
               break;
            }
         }
      }

      if(at_idx < auth_end && pw_colon_idx < at_idx && pw_colon_idx + 1 < at_idx) {
         out.append(s + i, pw_colon_idx + 1 - i);
         out.append("***", 3);
         i = at_idx;
      } else {
         out.append(s + i, auth_start - i);
         i = auth_start;
      }
   }
}

void ApiPolicy::RedactUrl(const char *raw_url, xstring &out)
{
   if(!raw_url || !*raw_url) {
      out.set("");
      return;
   }

   xstring_c input(raw_url);
   out.set("");

   const char *s = input.get();
   size_t len = strlen(s);
   // Scheme-less leading authority (user:pw@host, bm:pw@host), masked on the raw
   // text. Never parsed, never expanded; over-masking is acceptable.
   size_t resume = 0;
   if(!starts_with_scheme_slashes(s, len)) {
      size_t auth_end = 0;
      while(auth_end < len && s[auth_end] != '/')
         auth_end++;
      size_t last_at = auth_end;
      for(size_t k = 0; k < auth_end; k++) {
         if(s[k] == '@')
            last_at = k;
      }
      size_t colon = 0;
      while(colon < auth_end && s[colon] != ':')
         colon++;
      if(last_at < auth_end) {
         if(colon < last_at && colon + 1 < last_at) {
            out.append(s, colon + 1);
            out.append("***", 3);
            resume = last_at;
         }
      } else if(colon < auth_end
      && !(auth_end + 1 < len && s[auth_end - 1] == ':' && s[auth_end + 1] == '/')
      && !is_numeric_port(s + colon + 1, auth_end - colon - 1)) {
         // Raw '/' in the password: mask through a later '@'.
         size_t at = len;
         for(size_t k = auth_end; k < len; k++) {
            if(s[k] == '@')
               at = k;
         }
         if(at < len) {
            out.append(s, colon + 1);
            out.append("***", 3);
            resume = at;
         }
      }
   }
   redact_scheme_urls(s + resume, len - resume, false, out);
}

void ApiPolicy::RedactEmbeddedUrls(const char *raw_text, xstring &out)
{
   if(!raw_text || !*raw_text) {
      out.set("");
      return;
   }

   xstring_c input(raw_text);
   out.set("");

   const char *s = input.get();
   redact_scheme_urls(s, strlen(s), true, out);
}

void ApiPolicy::RedactEncodedToken(const char *encoded_text, xstring &out)
{
   if(!encoded_text || !*encoded_text) {
      out.set("");
      return;
   }

   xstring_c input(encoded_text);
   out.set("");

   const char *s = input.get();
   redact_scheme_urls(s, strlen(s), false, out, true);
}

void ApiPolicy::RedactSettingValue(const char *canonical_name, const char *raw_value, xstring &out)
{
   out.set("");
   if(!raw_value || !*raw_value)
      return;

   if(IsSecretSetting(canonical_name)) {
      out.set("***");
      return;
   }

   if(IsUrlCredentialSetting(canonical_name)) {
      RedactUrl(raw_value, out);
      return;
   }

   out.set(raw_value);
}

} // namespace lftp_api
