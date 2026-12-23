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
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "api/ApiPolicy.h"
#include "api/FsPath.h"
#include "misc.h"
#include "url.h"

namespace lftp_api {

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

ApiPolicy::ApiPolicy()
   : sealed(false),
     allow_tls_trust_mutation(false),
     allow_host_exec(false)
{
   char *cwd = realpath(".", 0);
   if(cwd) {
      allowed_local_dirs.Append(cwd);
      free(cwd);
   }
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

ApiStatus ApiPolicy::ClearAllowedLocalDirs()
{
   if(sealed)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "cannot modify sealed policy", "allowed_local_dirs");
   allowed_local_dirs.Empty();
   return ApiStatus::Ok();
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

lftp_api_tier_t ApiPolicy::ClassifySetting(const char *canonical_name)
{
   if(!canonical_name)
      return LFTP_API_TIER_1_SAFE;

   if(strcmp(canonical_name, "sftp:connect-program") == 0
   || strcmp(canonical_name, "sftp:server-program") == 0
   || strcmp(canonical_name, "fish:connect-program") == 0
   || strcmp(canonical_name, "fish:shell") == 0
   || strcmp(canonical_name, "xfer:verify-command") == 0
   || strcmp(canonical_name, "module:path") == 0
   || strcmp(canonical_name, "dns:use-fork") == 0
   || strncmp(canonical_name, "cmd:at-", 7) == 0) {
      return LFTP_API_TIER_3_HOST_EXEC;
   }

   if(strcmp(canonical_name, "ssl:ca-file") == 0
   || strcmp(canonical_name, "ssl:ca-path") == 0
   || strcmp(canonical_name, "ssl:crl-file") == 0
   || strcmp(canonical_name, "ssl:crl-path") == 0
   || strcmp(canonical_name, "ssl:cert-file") == 0
   || strcmp(canonical_name, "ssl:key-file") == 0
   || strcmp(canonical_name, "ssl:verify-certificate") == 0
   || strcmp(canonical_name, "ssl:check-hostname") == 0
   || strcmp(canonical_name, "ssl:priority") == 0
   || strcmp(canonical_name, "log:file") == 0
   || strcmp(canonical_name, "xfer:log-file") == 0
   || strcmp(canonical_name, "fish:use-list-marker") == 0   // off: a file name can end a listing
   || strncmp(canonical_name, "api:", 4) == 0) {
      return LFTP_API_TIER_2_SENSITIVE_FS_TLS;
   }

   return LFTP_API_TIER_1_SAFE;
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

ApiStatus ApiPolicy::CheckSettingWrite(const char *canonical_name, const char *closure, const char *new_value) const
{
   if(!canonical_name || !*canonical_name)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "setting name is empty", "name");

   if(strncmp(canonical_name, "api:", 4) == 0) {
      return ApiStatus::Error(
         LFTP_API_ERR_POLICY_DENIED,
         "api:* settings cannot be modified through API policy guard",
         canonical_name);
   }

   lftp_api_tier_t tier = ClassifySetting(canonical_name);
   if(tier == LFTP_API_TIER_3_HOST_EXEC && !allow_host_exec) {
      return ApiStatus::Error(
         LFTP_API_ERR_POLICY_DENIED,
         "setting blocked by policy (Tier 3 host execution disabled)",
         canonical_name);
   }

   if(tier == LFTP_API_TIER_2_SENSITIVE_FS_TLS && !allow_tls_trust_mutation) {
      return ApiStatus::Error(
         LFTP_API_ERR_POLICY_DENIED,
         "setting blocked by policy (Tier 2 TLS/log trust mutation disabled)",
         canonical_name);
   }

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

static ApiStatus handle_non_dir_component(const char *prefix_path, const StringSet &allowed_dirs)
{
   char *comp_res = realpath(prefix_path, 0);
   bool comp_allowed = comp_res && is_canonical_path_allowed(comp_res, allowed_dirs);
   free(comp_res);
   if(!comp_allowed)
      return outside_allowed_dirs_error();
   return ApiStatus::Error(
      LFTP_API_ERR_INVALID_ARGUMENT,
      "non-directory component in local path",
      "path",
      ENOTDIR);
}

ApiStatus ApiPolicy::ValidateLocalPath(const char *input_path, xstring_c *canonical_out) const
{
   if(!input_path || !*input_path)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local path is empty", "path");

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

   StringSet segs;
   const char *p = abs_raw.get();
   while(*p) {
      while(*p == '/')
         p++;
      if(!*p)
         break;
      const char *seg_end = strchr(p, '/');
      size_t len = seg_end ? static_cast<size_t>(seg_end - p) : strlen(p);
      if(len == 2 && p[0] == '.' && p[1] == '.')
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "parent directory traversal is not allowed", "path");
      if(!(len == 1 && p[0] == '.')) {
         xstring seg;
         seg.nset(p, static_cast<int>(len));
         segs.Append(seg.get());
      }
      p += len;
   }

   xstring prefix("/");
   xstring last_existing_prefix("/");
   int last_existing_idx = -1;

   for(int i = 0; i < segs.Count(); i++) {
      if(!prefix.ends_with("/"))
         prefix.append('/');
      prefix.append(segs[i]);

      struct stat lst;
      if(lstat(prefix.get(), &lst) == 0) {
         if(S_ISLNK(lst.st_mode)) {
            struct stat target_st;
            if(stat(prefix.get(), &target_st) != 0) {
               int saved_errno = errno;
               char *parent_res = realpath(last_existing_prefix.get(), 0);
               if(!parent_res)
                  return outside_allowed_dirs_error();
               xstring cand(parent_res);
               free(parent_res);
               if(!cand.ends_with("/"))
                  cand.append('/');
               cand.append(segs[i]);
               if(!is_canonical_path_allowed(cand.get(), allowed_local_dirs))
                  return outside_allowed_dirs_error();
               return ApiStatus::Error(
                  LFTP_API_ERR_POLICY_DENIED,
                  "dangling or unresolvable symlink in local path",
                  "path",
                  saved_errno);
            }
            if(i + 1 < segs.Count() && !S_ISDIR(target_st.st_mode))
               return handle_non_dir_component(prefix.get(), allowed_local_dirs);
         } else if(i + 1 < segs.Count() && !S_ISDIR(lst.st_mode)) {
            return handle_non_dir_component(prefix.get(), allowed_local_dirs);
         }
         last_existing_idx = i;
         last_existing_prefix.set(prefix);
      } else if(errno == ENOENT) {
         break;
      } else {
         int saved_errno = errno;
         char *parent_res = realpath(last_existing_prefix.get(), 0);
         if(!parent_res)
            return outside_allowed_dirs_error();
         xstring cand(parent_res);
         if(!cand.ends_with("/"))
            cand.append('/');
         cand.append(segs[i]);
         bool reachable = is_canonical_path_allowed(parent_res, allowed_local_dirs)
                       || is_canonical_path_allowed(cand.get(), allowed_local_dirs)
                       || is_strict_ancestor_of_any(cand.get(), allowed_local_dirs);
         free(parent_res);
         if(!reachable)
            return outside_allowed_dirs_error();
         lftp_api_err_t err_code = (saved_errno == EACCES || saved_errno == ELOOP)
            ? LFTP_API_ERR_POLICY_DENIED
            : LFTP_API_ERR_INVALID_ARGUMENT;
         return ApiStatus::Error(err_code, "cannot inspect local path", "path", saved_errno);
      }
   }

   char *resolved = realpath(last_existing_prefix.get(), 0);
   if(!resolved) {
      return outside_allowed_dirs_error();
   }

   xstring canonical(resolved);
   free(resolved);

   for(int i = last_existing_idx + 1; i < segs.Count(); i++) {
      if(!canonical.ends_with("/"))
         canonical.append('/');
      canonical.append(segs[i]);
   }

   if(!is_canonical_path_allowed(canonical.get(), allowed_local_dirs))
      return outside_allowed_dirs_error();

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
