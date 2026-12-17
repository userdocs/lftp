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
#include <sys/stat.h>
#include <unistd.h>
#include "api/ApiPolicy.h"
#include "misc.h"
#include "url.h"

namespace lftp_api {

static bool path_has_dotdot_segment(const char *path)
{
   if(!path)
      return false;
   const char *p = path;
   while(*p) {
      while(*p == '/')
         p++;
      if(!*p)
         break;
      const char *seg_end = strchr(p, '/');
      size_t len = seg_end ? static_cast<size_t>(seg_end - p) : strlen(p);
      if(len == 2 && p[0] == '.' && p[1] == '.')
         return true;
      p += len;
   }
   return false;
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
   if(stat(canon, &st) != 0 || !S_ISDIR(st.st_mode)) {
      int err = errno != 0 ? errno : ENOTDIR;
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

ApiStatus ApiPolicy::CheckSettingWrite(const char *canonical_name, const char *closure, const char *new_value) const
{
   (void)closure;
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

   if(strcmp(canonical_name, "xfer:destination-directory") == 0 && new_value && *new_value)
      return ValidateLocalPath(new_value);

   return ApiStatus::Ok();
}

static bool is_canonical_path_allowed(const char *canonical, const StringSet &allowed_dirs)
{
   if(!canonical || !*canonical)
      return false;
   size_t clen = strlen(canonical);
   for(int i = 0; i < allowed_dirs.Count(); i++) {
      const char *dir = allowed_dirs[i];
      if(!dir || !*dir)
         continue;
      if(strcmp(dir, "/") == 0) {
         if(canonical[0] == '/')
            return true;
         continue;
      }
      size_t dlen = strlen(dir);
      if(strcmp(canonical, dir) == 0
      || (clen > dlen && strncmp(canonical, dir, dlen) == 0 && canonical[dlen] == '/')) {
         return true;
      }
   }
   return false;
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

   if(path_has_dotdot_segment(input_path))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "parent directory traversal is not allowed", "path");

   xstring abs_raw;
   if(input_path[0] == '/') {
      abs_raw.set(input_path);
   } else {
      xstring_c cwd;
      cwd.set_allocated(xgetcwd());
      if(!cwd)
         return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "failed to resolve current working directory", "path", errno);
      if(path_has_dotdot_segment(cwd))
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

void ApiPolicy::RedactUrl(const char *raw_url, xstring &out)
{
   out.set("");
   if(!raw_url || !*raw_url)
      return;

   ParsedURL parsed(raw_url);
   if(parsed.pass && *parsed.pass) {
      parsed.pass.set("***");
      out.truncate();
      parsed.CombineTo(out);
      return;
   }

   out.set(raw_url);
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
