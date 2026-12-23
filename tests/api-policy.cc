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
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "lftp/api.h"
#include "api/ApiStatus.h"
#include "api/ApiPolicy.h"
#include "ConnectionSlot.h"
#include "FileAccess.h"
#include "LsCache.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "StringSet.h"
#include "alias.h"
#include "bookmark.h"
#include "url.h"

char *program_name;

static void test_error_mapping() {
   assert(lftp_api_err_http_status(LFTP_API_OK) == 200);
   assert(lftp_api_err_http_status(LFTP_API_ERR_INVALID_ARGUMENT) == 400);
   assert(lftp_api_err_http_status(LFTP_API_ERR_UNAUTHORIZED) == 401);
   assert(lftp_api_err_http_status(LFTP_API_ERR_POLICY_DENIED) == 403);
   assert(lftp_api_err_http_status(LFTP_API_ERR_NOT_FOUND) == 404);
   assert(lftp_api_err_http_status(LFTP_API_ERR_CONFLICT) == 409);
   assert(lftp_api_err_http_status(LFTP_API_ERR_PAYLOAD_TOO_LARGE) == 413);
   assert(lftp_api_err_http_status(LFTP_API_ERR_RATE_LIMITED) == 429);
   assert(lftp_api_err_http_status(LFTP_API_ERR_REMOTE_PROTOCOL) == 502);
   assert(lftp_api_err_http_status(LFTP_API_ERR_TIMEOUT) == 504);
   assert(lftp_api_err_http_status(LFTP_API_ERR_INTERNAL) == 500);
   assert(lftp_api_err_http_status(static_cast<lftp_api_err_t>(15)) == 500); // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange)

   assert(!strcmp(lftp_api_err_name(LFTP_API_OK), "OK"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_INVALID_ARGUMENT), "INVALID_ARGUMENT"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_UNAUTHORIZED), "UNAUTHORIZED"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_POLICY_DENIED), "POLICY_DENIED"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_NOT_FOUND), "NOT_FOUND"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_CONFLICT), "CONFLICT"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_PAYLOAD_TOO_LARGE), "PAYLOAD_TOO_LARGE"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_RATE_LIMITED), "RATE_LIMITED"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_REMOTE_PROTOCOL), "REMOTE_PROTOCOL"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_TIMEOUT), "TIMEOUT"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_INTERNAL), "INTERNAL"));
   assert(!strcmp(lftp_api_err_name(static_cast<lftp_api_err_t>(15)), "UNKNOWN")); // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange)

   lftp_api::ApiStatus ok = lftp_api::ApiStatus::Ok();
   assert(ok.ok());
   assert(ok.code == LFTP_API_OK);
   assert(ok.sys_errno == 0);

   lftp_api::ApiStatus err = lftp_api::ApiStatus::Error(
      LFTP_API_ERR_INVALID_ARGUMENT, "bad port", "port", 22);
   assert(!err.ok());
   assert(err.code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(!strcmp(err.message, "bad port"));
   assert(!strcmp(err.field, "port"));
   assert(err.sys_errno == 22);

   lftp_api::ApiStatus copied(err);
   assert(copied.code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(!strcmp(copied.message, "bad port"));
   assert(!strcmp(copied.field, "port"));
   assert(copied.sys_errno == 22);
   copied = ok;
   assert(copied.ok());
}

static void test_tier_classification_and_seal() {
   using namespace lftp_api;
   assert(ApiPolicy::ClassifySetting("net:limit-rate") == LFTP_API_TIER_1_SAFE);
   assert(ApiPolicy::ClassifySetting("xfer:destination-directory") == LFTP_API_TIER_1_SAFE);
   assert(ApiPolicy::ClassifySetting("ssl:ca-file") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("ssl:ca-path") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("ssl:crl-file") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("ssl:crl-path") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("ssl:cert-file") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("ssl:key-file") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("ssl:verify-certificate") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("ssl:check-hostname") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("ssl:priority") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("log:file") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("xfer:log-file") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("api:token-file") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("sftp:connect-program") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("sftp:server-program") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("fish:connect-program") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("fish:shell") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("fish:use-list-marker") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("xfer:verify-command") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("module:path") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("dns:use-fork") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("cmd:at-exit") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("cmd:at-queue-finish") == LFTP_API_TIER_3_HOST_EXEC);

   ApiPolicy p;
   assert(!p.IsSealed());
   assert(!p.AllowsTlsTrustMutation());
   assert(!p.AllowsHostExec());
   p.Seal();
   assert(p.IsSealed());

   assert(!p.SetAllowHostExec(true).ok());
   assert(p.SetAllowHostExec(true).code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.SetAllowTlsTrustMutation(true).code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.ClearAllowedLocalDirs().code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.AddAllowedLocalDir("/tmp").code == LFTP_API_ERR_POLICY_DENIED);

   assert(p.CheckSettingWrite("sftp:connect-program", 0, "/bin/evil").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("ssl:verify-certificate", 0, "no").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("fish:use-list-marker", "host", "no").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("api:token-file", 0, "/tmp/tok").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("net:max-retries", 0, "5").ok());
   assert(p.CheckSettingWrite("xfer:destination-directory", 0, "").ok());

   ApiPolicy unlocked;
   assert(unlocked.SetAllowTlsTrustMutation(true).ok());
   assert(unlocked.SetAllowHostExec(true).ok());
   unlocked.Seal();
   assert(unlocked.AllowsTlsTrustMutation());
   assert(unlocked.AllowsHostExec());
   assert(unlocked.CheckSettingWrite("ssl:verify-certificate", 0, "no").ok());
   assert(unlocked.CheckSettingWrite("fish:use-list-marker", "host", "no").ok());
   assert(unlocked.CheckSettingWrite("sftp:connect-program", 0, "/usr/bin/ssh").ok());
   // api:* writes remain hard-denied even when Tier 2 & Tier 3 are enabled
   assert(unlocked.CheckSettingWrite("api:token-file", 0, "/tmp/tok").code == LFTP_API_ERR_POLICY_DENIED);
}

static void test_local_path_confinement() {
   using namespace lftp_api;
   char tmpl[] = "/tmp/lftp-api-pol-XXXXXX";
   char *base = mkdtemp(tmpl);
   assert(base != 0);

   xstring allowed_dir;     allowed_dir.setf("%s/root", base);
   xstring real_sub;        real_sub.setf("%s/root/real_sub", base);
   xstring existing_f;      existing_f.setf("%s/root/real_sub/data.bin", base);
   xstring sibling_dir;     sibling_dir.setf("%s/root-secret", base);
   xstring sibling_file;    sibling_file.setf("%s/root-secret/file.txt", base);
   xstring outside_dir;     outside_dir.setf("%s/outside", base);
   xstring outside_file;    outside_file.setf("%s/outside/file.txt", base);
   xstring sym_escape;      sym_escape.setf("%s/root/escape", base);
   xstring sym_escape_file; sym_escape_file.setf("%s/root/escape_file", base);
   xstring sym_dangling;    sym_dangling.setf("%s/root/dangling", base);
   xstring sib_dangling;    sib_dangling.setf("%s/root-secret/dangling", base);
   xstring base_dangling;   base_dangling.setf("%s/dangling_in_base", base);
   xstring dangling_dst;    dangling_dst.setf("%s/outside/no-such-target", base);
   xstring sym_inside;      sym_inside.setf("%s/root/in_link", base);

   assert(mkdir(allowed_dir, 0700) == 0);
   assert(mkdir(real_sub, 0700) == 0);
   int fd = open(existing_f, O_CREAT | O_WRONLY, 0600);
   assert(fd >= 0);
   assert(close(fd) == 0);
   assert(mkdir(sibling_dir, 0700) == 0);
   fd = open(sibling_file, O_CREAT | O_WRONLY, 0600);
   assert(fd >= 0);
   assert(close(fd) == 0);
   assert(mkdir(outside_dir, 0700) == 0);
   fd = open(outside_file, O_CREAT | O_WRONLY, 0600);
   assert(fd >= 0);
   assert(close(fd) == 0);
   assert(symlink(outside_dir, sym_escape) == 0);
   assert(symlink(outside_file, sym_escape_file) == 0);
   assert(symlink(dangling_dst, sym_dangling) == 0);
   assert(symlink(dangling_dst, sib_dangling) == 0);
   assert(symlink(dangling_dst, base_dangling) == 0);
   assert(symlink(real_sub, sym_inside) == 0);

   ApiPolicy p;
   errno = EACCES; // a stale errno must not be reported for a non-directory
   ApiStatus not_dir = p.AddAllowedLocalDir(existing_f);
   assert(not_dir.code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(not_dir.sys_errno == ENOTDIR);
   assert(p.ClearAllowedLocalDirs().ok());
   assert(p.AddAllowedLocalDir(allowed_dir).ok());
   p.Seal();

   // Empty path must fail with INVALID_ARGUMENT
   assert(p.ValidateLocalPath("").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(p.ValidateLocalPath(0).code == LFTP_API_ERR_INVALID_ARGUMENT);

   // Non-existent leaf file inside allowed_dir must SUCCEED
   xstring new_leaf; new_leaf.setf("%s/subdir/new-download.iso", allowed_dir.get());
   xstring_c canon;
   assert(p.ValidateLocalPath(new_leaf, &canon).ok());
   assert(canon.get() != 0 && strstr(canon, "/subdir/new-download.iso") != 0);

   // Relative paths resolved against cwd must honor confinement
   char *saved_cwd = getcwd(0, 0);
   assert(saved_cwd != 0);
   assert(chdir(allowed_dir) == 0);
   assert(p.ValidateLocalPath("subdir/relative.iso", &canon).ok());
   assert(strstr(canon, "/subdir/relative.iso") != 0);
   assert(p.ValidateLocalPath("../outside/escape.iso").code == LFTP_API_ERR_POLICY_DENIED);
   assert(chdir(saved_cwd) == 0);
   free(saved_cwd);

   // Existing file and inside symlink must SUCCEED
   assert(p.ValidateLocalPath(existing_f, &canon).ok());
   xstring inside_via_link; inside_via_link.setf("%s/in_link/fresh.txt", allowed_dir.get());
   assert(p.ValidateLocalPath(inside_via_link, &canon).ok());
   assert(strstr(canon, "/real_sub/fresh.txt") != 0);

   // Prefix collision (/tmp/.../root-secret vs /tmp/.../root) must FAIL
   xstring sib_file; sib_file.setf("%s/steal.txt", sibling_dir.get());
   assert(p.ValidateLocalPath(sib_file).code == LFTP_API_ERR_POLICY_DENIED);

   // Dot-dot traversal must FAIL
   xstring dotdot; dotdot.setf("%s/../outside/file.txt", allowed_dir.get());
   assert(p.ValidateLocalPath(dotdot).code == LFTP_API_ERR_POLICY_DENIED);
   xstring dotdot_in; dotdot_in.setf("%s/subdir/../file.txt", allowed_dir.get());
   assert(p.ValidateLocalPath(dotdot_in).code == LFTP_API_ERR_POLICY_DENIED);

   // Intermediate symlink pointing outside allowed_dir must FAIL
   xstring via_sym; via_sym.setf("%s/escape/pwn.txt", allowed_dir.get());
   assert(p.ValidateLocalPath(via_sym).code == LFTP_API_ERR_POLICY_DENIED);

   // Dangling symlink (leaf or intermediate) inside allowed_dir must FAIL with dangling-symlink error
   ApiStatus st_in_dang = p.ValidateLocalPath(sym_dangling);
   assert(st_in_dang.code == LFTP_API_ERR_POLICY_DENIED);
   assert(st_in_dang.sys_errno == ENOENT);
   assert(strstr(st_in_dang.message, "dangling") != 0);
   xstring via_dangling; via_dangling.setf("%s/dangling/pwn.txt", allowed_dir.get());
   ApiStatus st_via_dang = p.ValidateLocalPath(via_dangling);
   assert(st_via_dang.code == LFTP_API_ERR_POLICY_DENIED);
   assert(st_via_dang.sys_errno == ENOENT);

   // In-bounds non-directory intermediate must return INVALID_ARGUMENT (ENOTDIR)
   xstring in_nondir; in_nondir.setf("%s/child", existing_f.get());
   ApiStatus st_in_nondir = p.ValidateLocalPath(in_nondir);
   assert(st_in_nondir.code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(st_in_nondir.sys_errno == ENOTDIR);

   // Out-of-bounds non-directory intermediate paths must return uniform POLICY_DENIED (sys_errno == 0)
   xstring sib_nondir; sib_nondir.setf("%s/child", sibling_file.get());
   ApiStatus st_sib_nondir = p.ValidateLocalPath(sib_nondir);
   assert(st_sib_nondir.code == LFTP_API_ERR_POLICY_DENIED);
   assert(st_sib_nondir.sys_errno == 0);
   assert(!strcmp(st_sib_nondir.message, "local path is outside allowed directories"));

   xstring esc_nondir; esc_nondir.setf("%s/escape/file.txt/child", allowed_dir.get());
   ApiStatus st_esc_nondir = p.ValidateLocalPath(esc_nondir);
   assert(st_esc_nondir.code == LFTP_API_ERR_POLICY_DENIED);
   assert(st_esc_nondir.sys_errno == 0);
   assert(!strcmp(st_esc_nondir.message, "local path is outside allowed directories"));

   xstring esc_file_sym; esc_file_sym.setf("%s/escape_file/child", allowed_dir.get());
   ApiStatus st_esc_fsym = p.ValidateLocalPath(esc_file_sym);
   assert(st_esc_fsym.code == LFTP_API_ERR_POLICY_DENIED);
   assert(st_esc_fsym.sys_errno == 0);
   assert(!strcmp(st_esc_fsym.message, "local path is outside allowed directories"));

   // Out-of-bounds dangling symlinks must also return uniform POLICY_DENIED (sys_errno == 0)
   ApiStatus st_sib_dang = p.ValidateLocalPath(sib_dangling);
   assert(st_sib_dang.code == LFTP_API_ERR_POLICY_DENIED);
   assert(st_sib_dang.sys_errno == 0);
   assert(!strcmp(st_sib_dang.message, "local path is outside allowed directories"));

   ApiStatus st_base_dang = p.ValidateLocalPath(base_dangling);
   assert(st_base_dang.code == LFTP_API_ERR_POLICY_DENIED);
   assert(st_base_dang.sys_errno == 0);
   assert(!strcmp(st_base_dang.message, "local path is outside allowed directories"));

   // xfer:destination-directory write must honor ValidateLocalPath
   assert(p.CheckSettingWrite("xfer:destination-directory", 0, sibling_dir).code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("xfer:destination-directory", 0, allowed_dir).ok());

   // The CLI treats the stored value as a URL (file:, ftp:, bm:, slot:) or expands "~", so
   // a non-empty value must start with "/" even when the cwd is an allowed root.
   {
      char *saved_cwd2 = getcwd(0, 0);
      assert(saved_cwd2 != 0);
      assert(chdir(allowed_dir) == 0);
      static const char *const not_absolute[] = {
         "file:/etc", "file:///etc", "ftp://host/x", "bm:loop", "slot:x", "~/x", "~root", "subdir/x", "real_sub",
         "./real_sub", " /etc", " ", "\t/x", "x", "http://u:pw@h/x"
      };
      for(size_t i = 0; i < sizeof(not_absolute) / sizeof(not_absolute[0]); i++) {
         ApiStatus st = p.CheckSettingWrite("xfer:destination-directory", 0, not_absolute[i]);
         if(st.code != LFTP_API_ERR_INVALID_ARGUMENT) {
            (void)fprintf(stderr, "destination-directory %s: code %d\n", not_absolute[i], st.code);
            abort();
         }
         assert(strlen(not_absolute[i]) < 4 || strstr(st.message, not_absolute[i]) == 0);
         assert(strstr(st.message, "pw") == 0);
      }
      assert(chdir(saved_cwd2) == 0);
      free(saved_cwd2);

      // an absolute value outside the roots stays POLICY_DENIED; empty stays accepted
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, "/etc").code == LFTP_API_ERR_POLICY_DENIED);
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, "").ok());
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, 0).ok());

      // an accepted absolute value must mean the same thing when stored raw: ".." after a
      // symlink or a missing directory, which would resolve elsewhere, is refused
      xstring dd;
      dd.setf("%s/escape/../real_sub", allowed_dir.get());
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, dd).code == LFTP_API_ERR_POLICY_DENIED);
      dd.setf("%s/in_link/../real_sub", allowed_dir.get());
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, dd).code == LFTP_API_ERR_POLICY_DENIED);
      dd.setf("%s/missing/../real_sub", allowed_dir.get());
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, dd).code == LFTP_API_ERR_POLICY_DENIED);
      dd.setf("%s/real_sub/..", allowed_dir.get());
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, dd).code == LFTP_API_ERR_POLICY_DENIED);
      // plain accepted forms: a symlink inside the root, "." segments, a not yet existing directory
      dd.setf("%s/in_link", allowed_dir.get());
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, dd).ok());
      dd.setf("%s/./real_sub//", allowed_dir.get());
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, dd).ok());
      dd.setf("%s/not-yet/created", allowed_dir.get());
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, dd).ok());
   }

   assert(unlink(sym_inside) == 0);
   assert(unlink(base_dangling) == 0);
   assert(unlink(sib_dangling) == 0);
   assert(unlink(sym_dangling) == 0);
   assert(unlink(sym_escape_file) == 0);
   assert(unlink(sym_escape) == 0);
   assert(unlink(outside_file) == 0);
   assert(unlink(sibling_file) == 0);
   assert(unlink(existing_f) == 0);
   assert(rmdir(real_sub) == 0);
   assert(rmdir(outside_dir) == 0);
   assert(rmdir(sibling_dir) == 0);
   assert(rmdir(allowed_dir) == 0);
   assert(rmdir(base) == 0);
}

static void test_redaction() {
   using namespace lftp_api;
   xstring out;
   ApiPolicy::RedactSettingValue("http:authorization", "Basic dXNlcjpwYXNz", out);
   assert(!strcmp(out, "***"));

   ApiPolicy::RedactSettingValue("http:authorization", "", out);
   assert(!strcmp(out, ""));
   ApiPolicy::RedactSettingValue("http:authorization", 0, out);
   assert(!strcmp(out, ""));

   ApiPolicy::RedactSettingValue("http:proxy", "http://alice:TopSecret123@proxy.internal:3128", out);
   assert(strstr(out, "TopSecret123") == 0);
   assert(strstr(out, "alice:***@proxy.internal:3128") != 0);

   ApiPolicy::RedactSettingValue("ftp:proxy", "ftp://bob:Pass!9@proxy.internal:2121", out);
   assert(strstr(out, "Pass!9") == 0);
   assert(strstr(out, "bob:***@proxy.internal:2121") != 0);

   ApiPolicy::RedactSettingValue("http:proxy", "http://proxy.internal:3128", out);
   assert(!strcmp(out, "http://proxy.internal:3128"));

   ApiPolicy::RedactSettingValue("ftp:anon-user", "anonymous", out);
   assert(!strcmp(out, "anonymous"));

   // Non-secret settings containing "pass" substring in "passive" or "save-passwords" must not be redacted
   ApiPolicy::RedactSettingValue("ftp:passive-mode", "on", out);
   assert(!strcmp(out, "on"));
   ApiPolicy::RedactSettingValue("bmk:save-passwords", "no", out);
   assert(!strcmp(out, "no"));
}

static void test_redaction_delimiters_and_nested() {
   using namespace lftp_api;
   xstring out;

   static const char kDelims[] = "#?;()'\"`<>";
   for(size_t i = 0; kDelims[i]; i++) {
      char url[64];
      char text[96];
      int url_len = snprintf(url, sizeof(url), "http://alice:pa%css@proxy:3128", kDelims[i]);
      int text_len = snprintf(text, sizeof(text), "see ftp://alice:pa%css@host/new now", kDelims[i]);
      assert(url_len > 0 && text_len > 0);

      ApiPolicy::RedactUrl(url, out);
      assert(!strcmp(out, "http://alice:***@proxy:3128"));
      ApiPolicy::RedactEmbeddedUrls(url, out);
      assert(!strcmp(out, "http://alice:***@proxy:3128"));
      ApiPolicy::RedactEmbeddedUrls(text, out);
      assert(!strcmp(out, "see ftp://alice:***@host/new now"));
   }

   ApiPolicy::RedactSettingValue("http:proxy", "http://alice:pa#ss@proxy:3128", out);
   assert(!strcmp(out, "http://alice:***@proxy:3128"));
   ApiPolicy::RedactSettingValue("http:proxy", "http://alice:pa?ss@proxy:3128", out);
   assert(!strcmp(out, "http://alice:***@proxy:3128"));

   ApiPolicy::RedactUrl("http://alice:pa ss@proxy", out);
   assert(!strcmp(out, "http://alice:***@proxy"));

   ApiPolicy::RedactUrl("http://sso/login?next=ftp://u:secret@h/", out);
   assert(!strcmp(out, "http://sso/login?next=ftp://u:***@h/"));
   ApiPolicy::RedactEmbeddedUrls("http://sso/login?next=ftp://u:secret@h/", out);
   assert(!strcmp(out, "http://sso/login?next=ftp://u:***@h/"));

   ApiPolicy::RedactUrl("http://h1,ftp://u:secret@h2", out);
   assert(!strcmp(out, "http://h1,ftp://u:***@h2"));
   ApiPolicy::RedactEmbeddedUrls("http://h1,ftp://u:secret@h2", out);
   assert(!strcmp(out, "http://h1,ftp://u:***@h2"));

   ApiPolicy::RedactEmbeddedUrls("'ftp://h1','ftp://u:p@h2'", out);
   assert(!strcmp(out, "'ftp://h1','ftp://u:***@h2'"));

   static const char *const kPlain[] = {
      "http://h/p?q=1#frag", "ftp://host:21/dir/file", "https://h?x=1", "http://h#f"
   };
   for(size_t i = 0; i < sizeof(kPlain) / sizeof(kPlain[0]); i++) {
      ApiPolicy::RedactUrl(kPlain[i], out);
      assert(!strcmp(out, kPlain[i]));
      ApiPolicy::RedactEmbeddedUrls(kPlain[i], out);
      assert(!strcmp(out, kPlain[i]));
   }
}

static void check_both(const char *in, const char *want, const char *secret) {
   using namespace lftp_api;
   xstring out;
   ApiPolicy::RedactUrl(in, out);
   assert(!strcmp(out, want));
   assert(!strstr(out, secret));
   if(strstr(in, "://")) {
      ApiPolicy::RedactEmbeddedUrls(in, out);
      assert(!strcmp(out, want));
      assert(!strstr(out, secret));
   }
}

static void test_redaction_schemeless_and_slash() {
   using namespace lftp_api;
   xstring out;

   // Scheme-less leading authority combined with a later scheme:// URL.
   ApiPolicy::RedactUrl("bob:pw@h1,ftp://u:secret@h2", out);
   assert(!strcmp(out, "bob:***@h1,ftp://u:***@h2"));
   assert(!strstr(out, "secret") && !strstr(out, "pw@"));
   ApiPolicy::RedactUrl("bob:pw@h/x?next=ftp://u:a%2Fb@h2/", out);
   assert(!strcmp(out, "bob:***@h/x?next=ftp://u:***@h2/"));
   assert(!strstr(out, "a%2Fb") && !strstr(out, "a/b"));

   // bm: / slot: scheme-less credentials, never expanded.
   ApiPolicy::RedactUrl("bm:secret@host", out);
   assert(!strcmp(out, "bm:***@host"));
   ApiPolicy::RedactUrl("slot:secret@host", out);
   assert(!strcmp(out, "slot:***@host"));

   // Raw '/' in a password.
   check_both("http://alice:pa/ss@proxy:3128", "http://alice:***@proxy:3128", "pa/ss");
   check_both("alice:pa/ss@proxy:3128", "alice:***@proxy:3128", "pa/ss");
   ApiPolicy::RedactSettingValue("http:proxy", "http://alice:pa/ss@proxy:3128", out);
   assert(!strcmp(out, "http://alice:***@proxy:3128"));
   assert(!strstr(out, "pa/ss"));

   // Unchanged: numeric port and bracketed IPv6.
   static const char *const kKeep[] = {
      "http://h:21/a@b", "http://[::1]:80/a@b", "http://[::1]/a@b"
   };
   for(size_t i = 0; i < sizeof(kKeep) / sizeof(kKeep[0]); i++) {
      ApiPolicy::RedactUrl(kKeep[i], out);
      assert(!strcmp(out, kKeep[i]));
      ApiPolicy::RedactEmbeddedUrls(kKeep[i], out);
      assert(!strcmp(out, kKeep[i]));
   }

   // Output aliases input (scheme-less branch).
   out.set("bob:pw@h1,ftp://u:secret@h2");
   ApiPolicy::RedactUrl(out.get(), out);
   assert(!strcmp(out, "bob:***@h1,ftp://u:***@h2"));
}

// The search for a later '@' is not made again for every URL of one token, so
// a long run of URLs without one is scanned in linear time.
static void test_redaction_long_text() {
   using namespace lftp_api;
   xstring out;

   // the search goes on over the end of a token, and finds an '@' behind it
   static const char *const kIn = "a://b:c/a://b:c/ a://b:c/a://b:c/d@h a://b:c/";
   ApiPolicy::RedactEmbeddedUrls(kIn, out);
   assert(!strcmp(out, "a://b:c/a://b:c/ a://b:***@h a://b:c/"));
   ApiPolicy::RedactEncodedToken(kIn, out);
   assert(!strcmp(out, "a://b:***@h a://b:c/"));

   xstring text("");
   while(text.length() < static_cast<size_t>(1024) * 1024)
      text.append("a://b:c/");

   alarm(60);   // a quadratic scan takes minutes
   ApiPolicy::RedactEmbeddedUrls(text.get(), out);
   assert(out.eq(text));
   ApiPolicy::RedactEncodedToken(text.get(), out);
   assert(out.eq(text));
   ApiPolicy::RedactUrl(text.get(), out);
   assert(out.eq(text));
   alarm(0);
}

static void test_protocol_allowlist_and_dlopen_traversal_guard() {
   using namespace lftp_api;
   ApiPolicy p;

   static const char *const kDefaultAllowed[] = {
      "ftp", "FTPS", "http", "https", "hftp", "sftp", "fish", "file"
   };
   for(size_t i = 0; i < sizeof(kDefaultAllowed) / sizeof(kDefaultAllowed[0]); i++) {
      ApiStatus st = p.CheckProtocol(kDefaultAllowed[i]);
      assert(st.ok());
      assert(st.code == LFTP_API_OK);
   }

   static const char *const kUnknownDenied[] = {
      "gopher", "bm", "slot", "BM", "SLOT"
   };
   for(size_t i = 0; i < sizeof(kUnknownDenied) / sizeof(kUnknownDenied[0]); i++) {
      ApiStatus st = p.CheckProtocol(kUnknownDenied[i]);
      assert(st.code == LFTP_API_ERR_POLICY_DENIED);
      assert(!strcmp(st.field, "proto"));
   }

   assert(p.CheckProtocol(0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(!strcmp(p.CheckProtocol(0).field, "proto"));
   assert(p.CheckProtocol("").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(!strcmp(p.CheckProtocol("").field, "proto"));
   assert(p.CheckProtocol("abcdefghijklmnopqrstuvwxyz0123456").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(!strcmp(p.CheckProtocol("abcdefghijklmnopqrstuvwxyz0123456").field, "proto"));

   static const char *const kTraversalDenied[] = {
      "../../../../tmp/evil",
      "ftp/../../evil",
      "file:",
      "ftp://host"
   };
   for(size_t i = 0; i < sizeof(kTraversalDenied) / sizeof(kTraversalDenied[0]); i++) {
      ApiStatus st = p.CheckProtocol(kTraversalDenied[i]);
      assert(st.code == LFTP_API_ERR_POLICY_DENIED);
      assert(!strcmp(st.field, "proto"));
   }

   ApiPolicy custom;
   assert(custom.ClearAllowedProtocols().ok());
   assert(custom.CheckProtocol("ftp").code == LFTP_API_ERR_POLICY_DENIED);
   assert(custom.AddAllowedProtocol("HTTPS").ok());
   assert(custom.AddAllowedProtocol("https").ok());
   assert(custom.CheckProtocol("https").ok());
   assert(custom.CheckProtocol("HTTPS").ok());
   assert(custom.CheckProtocol("ftp").code == LFTP_API_ERR_POLICY_DENIED);
   assert(custom.CheckProtocol("http").code == LFTP_API_ERR_POLICY_DENIED);

   ApiStatus bad_proto = custom.AddAllowedProtocol("../bad");
   assert(bad_proto.code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(!strcmp(bad_proto.field, "proto"));
   assert(custom.AddAllowedProtocol("").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(custom.AddAllowedProtocol(0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(custom.AddAllowedProtocol("abcdefghijklmnopqrstuvwxyz0123456").code == LFTP_API_ERR_INVALID_ARGUMENT);

   custom.Seal();
   ApiStatus clear_sealed = custom.ClearAllowedProtocols();
   assert(clear_sealed.code == LFTP_API_ERR_POLICY_DENIED);
   assert(!strcmp(clear_sealed.field, "allowed_protocols"));
   ApiStatus add_sealed = custom.AddAllowedProtocol("ftp");
   assert(add_sealed.code == LFTP_API_ERR_POLICY_DENIED);
   assert(!strcmp(add_sealed.field, "allowed_protocols"));

   ApiPolicy dir_pol;
   char *cwd = realpath(".", 0);
   assert(cwd != 0);
   assert(dir_pol.FirstAllowedLocalDir() != 0);
   assert(!strcmp(dir_pol.FirstAllowedLocalDir(), cwd));
   free(cwd);
   assert(dir_pol.ClearAllowedLocalDirs().ok());
   assert(dir_pol.FirstAllowedLocalDir() == 0);
}

static void test_redact_embedded_urls() {
   using namespace lftp_api;
   xstring out;

   ApiPolicy::RedactEmbeddedUrls(
      "File moved to `ftp://alice:s3cr3t@127.0.0.1:2121/new' (retry)", out);
   assert(!strcmp(out, "File moved to `ftp://alice:***@127.0.0.1:2121/new' (retry)"));

   ApiPolicy::RedactEmbeddedUrls("Redirect (http://u:p@host) failed", out);
   assert(!strcmp(out, "Redirect (http://u:***@host) failed"));

   ApiPolicy::RedactEmbeddedUrls(
      "open http://u1:p1@h1 && open https://u2:p2@h2/p", out);
   assert(!strcmp(out, "open http://u1:***@h1 && open https://u2:***@h2/p"));

   ApiPolicy::RedactEmbeddedUrls(
      "open http://u1@h1 && open https://h2/path?k=v", out);
   assert(!strcmp(out, "open http://u1@h1 && open https://h2/path?k=v"));

   // '[' stands for an IPv6 address only when one follows
   ApiPolicy::RedactEmbeddedUrls("open ftp://[::1]:21/a@b and ftp://[fe80::1%eth0]/c@d", out);
   assert(!strcmp(out, "open ftp://[::1]:21/a@b and ftp://[fe80::1%eth0]/c@d"));
   ApiPolicy::RedactEmbeddedUrls("open ftp://[u:pa/ss@h/p now", out);
   assert(!strcmp(out, "open ftp://[u:***@h/p now"));
   ApiPolicy::RedactUrl("ftp://[x]:pa/ss@h", out);
   assert(!strcmp(out, "ftp://[x]:***@h"));

   ApiPolicy::RedactEmbeddedUrls("plain text without any urls", out);
   assert(!strcmp(out, "plain text without any urls"));

   ApiPolicy::RedactEmbeddedUrls(0, out);
   assert(!strcmp(out, ""));
   ApiPolicy::RedactEmbeddedUrls("", out);
   assert(!strcmp(out, ""));

   // Aliasing guard (raw_url / raw_text == out.get())
   out.set("ftp://alice:AliasSecret@127.0.0.1/dir");
   ApiPolicy::RedactUrl(out.get(), out);
   assert(!strcmp(out, "ftp://alice:***@127.0.0.1/dir"));

   out.set("Error on `ftp://alice:AliasSecret@127.0.0.1/dir'");
   ApiPolicy::RedactEmbeddedUrls(out.get(), out);
   assert(!strcmp(out, "Error on `ftp://alice:***@127.0.0.1/dir'"));

   // Pre-flight Ruling #2: bm: / slot: must never expand or recurse via ParsedURL
   FileAccess::ClassInit();
   ResMgr::Set("bmk:auto-sync", 0, "no");
   lftp_bookmarks.Add("loop", "bm:loop");
   {
      SMTaskRef<FileAccess> slot_fa(FileAccess::New("ftp", "slot.example.com"));
      assert(slot_fa.get() != 0);
      slot_fa->Login("slotuser", "slotsecret");
      ConnectionSlot::Set("prod", slot_fa);
   }

   ApiPolicy::RedactUrl("bm:loop", out);
   assert(!strcmp(out, "bm:loop"));
   ApiPolicy::RedactUrl("bm://loop", out);
   assert(!strcmp(out, "bm://loop"));
   ApiPolicy::RedactUrl("BM://alice:bmkpass@loop/path", out);
   assert(!strcmp(out, "BM://alice:***@loop/path"));
   ApiPolicy::RedactUrl("slot:prod", out);
   assert(!strcmp(out, "slot:prod"));
   ApiPolicy::RedactUrl("slot://prod", out);
   assert(!strcmp(out, "slot://prod"));
   ApiPolicy::RedactUrl("SLOT://bob:slotpw@prod/dir", out);
   assert(!strcmp(out, "SLOT://bob:***@prod/dir"));

   ApiPolicy::RedactEmbeddedUrls(
      "targets: bm:loop bm://loop bm://u:pw1@loop slot:prod slot://u:pw2@prod/x", out);
   assert(!strcmp(
      out,
      "targets: bm:loop bm://loop bm://u:***@loop slot:prod slot://u:***@prod/x"));

   lftp_bookmarks.Remove("loop");
   ResMgr::Set("bmk:auto-sync", 0, static_cast<const char *>(0));
   ConnectionSlot::Cleanup();
   SessionPool::CloseAllNonBlocking();
   SMTask::CollectGarbage();
}

static void test_core_structured_helpers() {
   FileAccess::ClassInit();

   // 1. ConnectionSlot::ListNames & ConnectionSlot::Remove
   {
      SMTaskRef<FileAccess> fa(FileAccess::New("ftp", "example.com"));
      assert(fa.get() != 0);
      ConnectionSlot::Set("beta", fa);
      ConnectionSlot::Set("alpha", fa);

      StringSet names;
      ConnectionSlot::ListNames(names);
      assert(names.Count() == 2);
      assert(!strcmp(names[0], "alpha"));
      assert(!strcmp(names[1], "beta"));

      ConnectionSlot::Remove("alpha");
      assert(ConnectionSlot::FindSession("alpha") == 0);
      assert(ConnectionSlot::FindSession("beta") != 0);
      ConnectionSlot::Remove(0);

      ConnectionSlot::ListNames(names);
      assert(names.Count() == 1);
      assert(!strcmp(names[0], "beta"));

      ConnectionSlot::Cleanup();
      ConnectionSlot::ListNames(names);
      assert(names.Count() == 0);
   }
   SessionPool::CloseAllNonBlocking();
   SMTask::CollectGarbage();

   // 2. SessionPool::PoolCapacity, PeekSession, CloseSession, CloseAllNonBlocking
   {
      int cap = SessionPool::PoolCapacity();
      assert(cap > 0);
      assert(SessionPool::PeekSession(-1) == 0);
      assert(SessionPool::PeekSession(cap) == 0);

      FileAccess *fa = FileAccess::New("ftp", "cache.example.com");
      assert(fa != 0);
      SessionPool::Reuse(fa);

      int idx = -1;
      for(int i = 0; i < cap; i++) {
         if(SessionPool::PeekSession(i) != 0) {
            idx = i;
            break;
         }
      }
      assert(idx >= 0);
      const FileAccess *peek1 = SessionPool::PeekSession(idx);
      const FileAccess *peek2 = SessionPool::PeekSession(idx);
      assert(peek1 == fa);
      assert(peek2 == fa);

      assert(SessionPool::CloseSession(idx));
      assert(SessionPool::PeekSession(idx) == 0);
      assert(!SessionPool::CloseSession(idx));
      assert(!SessionPool::CloseSession(-1));
      assert(!SessionPool::CloseSession(cap));
      SMTask::CollectGarbage();

      FileAccess *p1 = FileAccess::New("ftp", "cache1.example.com");
      FileAccess *p2 = FileAccess::New("ftp", "cache2.example.com");
      assert(p1 != 0 && p2 != 0);
      SessionPool::Reuse(p1);
      SessionPool::Reuse(p2);
      assert(SessionPool::CloseAllNonBlocking() == 2);
      assert(SessionPool::CloseAllNonBlocking() == 0);
      SMTask::CollectGarbage();
   }

   // 3. Alias::First, Next, Name, Value
   {
      Alias::Add("zz", "cls -la");
      Alias::Add("aa", "pwd");

      const Alias *first = Alias::First();
      assert(first != 0);
      assert(!strcmp(first->Name(), "aa"));
      assert(!strcmp(first->Value(), "pwd"));

      const Alias *second = first->Next();
      assert(second != 0);
      assert(!strcmp(second->Name(), "zz"));
      assert(!strcmp(second->Value(), "cls -la"));
      assert(second->Next() == 0);

      Alias::Del("aa");
      Alias::Del("zz");
      assert(Alias::First() == 0);
   }

   // 4. LsCache::GetStats
   {
      assert(FileAccess::cache != 0);
      FileAccess::cache->Flush();

      long bytes_used = -1;
      int entry_count = -1;
      long max_bytes = -1;
      bool enabled = false;
      FileAccess::cache->GetStats(&bytes_used, &entry_count, &max_bytes, &enabled);
      assert(bytes_used == 0);
      assert(entry_count == 0);
      assert(max_bytes > 0);
      assert(enabled);
      FileAccess::cache->GetStats(0, 0, 0, 0);

      SMTaskRef<FileAccess> fa(FileAccess::New("ftp", "lscache.example.com"));
      assert(fa.get() != 0);
      static const char kListing[] = "drwxr-xr-x 2 ftp ftp 4096 Jan 01 00:00 pub\r\n";
      FileAccess::cache->Add(
         fa, "", FileAccess::LONG_LIST, FileAccess::OK,
         kListing, static_cast<int>(sizeof(kListing) - 1));

      FileAccess::cache->GetStats(&bytes_used, &entry_count, &max_bytes, &enabled);
      assert(entry_count == 1);
      assert(bytes_used > 0);
      assert(enabled);

      FileAccess::cache->Flush();
      FileAccess::cache->GetStats(&bytes_used, &entry_count, 0, 0);
      assert(entry_count == 0);
      assert(bytes_used == 0);
   }

   ConnectionSlot::Cleanup();
   SessionPool::CloseAllNonBlocking();
   FileAccess::cache->Flush();
   SMTask::CollectGarbage();
   FileAccess::ClassCleanup();
}

static int pool_occupied_count() {
   int n = 0;
   for(int i = 0; i < SessionPool::PoolCapacity(); i++) {
      if(SessionPool::PeekSession(i))
         n++;
   }
   return n;
}

static int cache_entry_count() {
   int entries = -1;
   FileAccess::cache->GetStats(0, &entries, 0, 0);
   return entries;
}

static FileAccess *make_login(const char *proto, const char *host, const char *user) {
   FileAccess *fa = FileAccess::New(proto, host);
   assert(fa != 0);
   fa->Login(user, "pw");
   return fa;
}

// A listing cached for one login is dropped for exactly that login and site.
static void test_cache_forget_site() {
   FileAccess::ClassInit();
   FileAccess::cache->Flush();
   assert(cache_entry_count() == 0);

   SMTaskRef<FileAccess> alice_h1(make_login("ftp", "h1", "alice"));
   SMTaskRef<FileAccess> bob_h1(make_login("ftp", "h1", "bob"));
   SMTaskRef<FileAccess> alice_h2(make_login("ftp", "h2", "alice"));
   FileAccess::cache->SetDirectory(alice_h1, "x", true);
   FileAccess::cache->SetDirectory(bob_h1, "x", true);
   FileAccess::cache->SetDirectory(alice_h2, "x", true);
   assert(cache_entry_count() == 3);
   assert(FileAccess::cache->IsDirectory(alice_h1, "x") == 1);

   FileAccess::cache->ForgetSite(alice_h1);
   assert(cache_entry_count() == 2);
   assert(FileAccess::cache->IsDirectory(alice_h1, "x") == -1);
   assert(FileAccess::cache->IsDirectory(bob_h1, "x") == 1);
   assert(FileAccess::cache->IsDirectory(alice_h2, "x") == 1);

   // another password is another site: nothing of it is forgotten
   SMTaskRef<FileAccess> other_pw(FileAccess::New("ftp", "h2"));
   other_pw->Login("alice", "different");
   FileAccess::cache->ForgetSite(other_pw);
   assert(cache_entry_count() == 2);

   FileAccess::cache->ForgetSite(bob_h1);
   FileAccess::cache->ForgetSite(alice_h2);
   assert(cache_entry_count() == 0);

   FileAccess::cache->Flush();
   SessionPool::CloseAllNonBlocking();
   SMTask::CollectGarbage();
}

// IsDirectory clones the session to look at the cache. The clone holds the
// password and must never end up parked in the 64-entry connection pool.
static void test_cache_is_directory_does_not_pool_clones() {
   FileAccess::ClassInit();
   FileAccess::cache->Flush();
   SessionPool::CloseAllNonBlocking();
   SMTask::CollectGarbage();

   SMTaskRef<FileAccess> fa(make_login("ftp", "h1", "alice"));
   FileAccess::cache->SetDirectory(fa, "x", true);
   int before = pool_occupied_count();
   assert(before == 0);
   for(int i = 0; i < 100; i++) {
      assert(FileAccess::cache->IsDirectory(fa, "x") == 1);
      assert(FileAccess::cache->IsDirectory(fa, "y") == -1);
   }
   SMTask::CollectGarbage();
   assert(pool_occupied_count() == before);

   FileAccess::cache->Flush();
   SMTask::CollectGarbage();
}

static void test_redirect_restriction_is_inherited() {
   FileAccess::ClassInit();
   SMTaskRef<FileAccess> fa(FileAccess::New("ftp", "h1"));
   assert(!fa->RedirectsRestricted());
   SMTaskRef<FileAccess> plain_clone(fa->Clone());
   assert(!plain_clone->RedirectsRestricted());

   fa->RestrictRedirects();
   assert(fa->RedirectsRestricted());
   SMTaskRef<FileAccess> clone(fa->Clone());
   assert(clone->RedirectsRestricted());
   SMTaskRef<FileAccess> second(clone->Clone());
   assert(second->RedirectsRestricted());

   fa->RestrictRedirects(false);
   assert(!fa->RedirectsRestricted());
   assert(clone->RedirectsRestricted());   // a clone is independent
   SMTask::CollectGarbage();
}

// Text that came from a server (Location, HTML links, DAV:href, tracker URLs) never names a
// local bookmark or slot: ParsedURL with local_aliases=false parses bm:/slot: like plain text.
static void test_server_text_does_not_expand_local_aliases()
{
   FileAccess::ClassInit();
   ResMgr::Set("bmk:auto-sync", 0, "no");
   lftp_bookmarks.Add("self", "bm:self");
   lftp_bookmarks.Add("priv", "http://h/private/");
   {
      SMTaskRef<FileAccess> slot_fa(FileAccess::New("ftp", "slot.example.com"));
      assert(slot_fa.get() != 0);
      ConnectionSlot::Set("NAME", slot_fa);
   }

   static const char *const texts[] = {
      "bm:self", "bm:priv", "bm:priv/x", "slot:NAME", "slot:NAME/x", "BM:priv",
      "bm://priv/x", "slot://NAME/x"
   };
   for(size_t i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
      ParsedURL u(texts[i], true, true, false);
      assert(!u.proto);
      assert(u.path && !strcmp(u.path, texts[i]));
      assert(!url::is_url(texts[i], false));
      // without a required protocol it still names no protocol, host or bookmark
      ParsedURL v(texts[i], false, true, false);
      assert(!v.proto);
   }
   assert(url::is_url("http://h/x", false));
   assert(url::is_url("http://h/x"));

   // the default still expands, for text the user typed
   ParsedURL e("bm:priv", true);
   assert(e.proto && !strcmp(e.proto, "http"));
   assert(e.host && !strcmp(e.host, "h"));
   assert(url::is_url("bm:priv"));

   lftp_bookmarks.Remove("self");
   lftp_bookmarks.Remove("priv");
   ResMgr::Set("bmk:auto-sync", 0, static_cast<const char *>(0));
   ConnectionSlot::Cleanup();
   SMTask::CollectGarbage();
}

static void test_check_host_and_default_protocol()
{
   using namespace lftp_api;
   static const char *const good[] = {
      "example.com", "a", "host-1.example.org", "127.0.0.1", "_x.example", "::1", "[::1]", "fe80::1%eth0",
      "[fe80::1%en-0.1]", "2001:db8::ff:1.2.3.4", "host\xc3\xbc.de"
   };
   for(size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++)
      assert(ApiPolicy::CheckHost(good[i]).ok());

   static const char *const bad[] = {
      "", "-oProxyCommand=x", "-", "-a", "a b", "a/b", "a@b", "a;b", "a:b:zz", "::1%", "[::1", "::1]", "::g",
      "fe80::1%a b", "a`b", "a$b", "a=b", "[]", "a\tb", "a%2Db"
   };
   for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
      ApiStatus st = ApiPolicy::CheckHost(bad[i]);
      assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(st.field && !strcmp(st.field, "host"));
      assert(!strstr(st.message, "oProxy"));
   }
   assert(ApiPolicy::CheckHost(0).code == LFTP_API_ERR_INVALID_ARGUMENT);

   ApiPolicy policy;
   assert(policy.CheckSettingWrite("cmd:default-protocol", 0, "ftp").ok());
   assert(policy.CheckSettingWrite("cmd:default-protocol", 0, "SFTP").ok());
   assert(policy.CheckSettingWrite("cmd:default-protocol", 0, 0).ok());
   assert(policy.CheckSettingWrite("cmd:default-protocol", 0, "file").code == LFTP_API_ERR_POLICY_DENIED);
   assert(policy.CheckSettingWrite("cmd:default-protocol", 0, "FiLe").code == LFTP_API_ERR_POLICY_DENIED);
   assert(policy.CheckSettingWrite("cmd:default-protocol", 0, "gopher").code == LFTP_API_ERR_POLICY_DENIED);
   assert(policy.CheckSettingWrite("cmd:default-protocol", 0, "bm").code == LFTP_API_ERR_POLICY_DENIED);
   assert(policy.CheckSettingWrite("cmd:default-protocol", 0, "../x").code == LFTP_API_ERR_POLICY_DENIED);

   // proxy settings never carry bookmark or slot references (stored credentials, unbounded expansion)
   static const char *const proxy_names[] = {"ftp:proxy", "http:proxy", "https:proxy", "hftp:proxy"};
   static const char *const refs[] = {"bm:x", "BM:x", "Bm://x", "slot:x", "SLOT://x/y", "  slot:x"};
   for(size_t n = 0; n < sizeof(proxy_names) / sizeof(proxy_names[0]); n++) {
      for(size_t v = 0; v < sizeof(refs) / sizeof(refs[0]); v++) {
         ApiStatus st = policy.CheckSettingWrite(proxy_names[n], 0, refs[v]);
         assert(st.code == LFTP_API_ERR_POLICY_DENIED);
         assert(!strstr(st.message.get(), "x/y") && !strstr(st.message.get(), "bm:"));
      }
      assert(policy.CheckSettingWrite(proxy_names[n], 0, "http://proxy.example.com:3128").ok());
      assert(policy.CheckSettingWrite(proxy_names[n], 0, "bmx.example.com").ok());
      assert(policy.CheckSettingWrite(proxy_names[n], 0, 0).ok());
   }
   assert(policy.CheckSettingWrite("net:no-proxy", 0, "bm:x").ok());
}

static void test_control_characters_in_setting_writes() {
   using namespace lftp_api;
   char tmpl[] = "/tmp/lftp-api-cc-XXXXXX";
   char *dir = mkdtemp(tmpl);
   assert(dir != 0);
   char *canon = realpath(dir, 0);
   assert(canon != 0);

   // Newline, CR, TAB, other C0 bytes and DEL in a value or a closure would split or reshape
   // a line when the "set" dump or "mirror --script" output is sourced; refuse without echoing.
   static const char *const bad_suffix[] = {"\n!id #", "\r!id", "\t", "\x01", "\x1f", "\x7f"};
   ApiPolicy locked;
   assert(locked.ClearAllowedLocalDirs().ok());
   assert(locked.AddAllowedLocalDir(canon).ok());
   locked.Seal();
   ApiPolicy unlocked;
   assert(unlocked.ClearAllowedLocalDirs().ok());
   assert(unlocked.AddAllowedLocalDir(canon).ok());
   assert(unlocked.SetAllowTlsTrustMutation(true).ok());
   assert(unlocked.SetAllowHostExec(true).ok());
   unlocked.Seal();

   const ApiPolicy *const policies[] = {&locked, &unlocked};
   for(size_t pi = 0; pi < 2; pi++) {
      const ApiPolicy &p = *policies[pi];
      for(size_t i = 0; i < sizeof(bad_suffix) / sizeof(bad_suffix[0]); i++) {
         xstring dd;
         dd.setf("%s/sub%s", canon, bad_suffix[i]);
         ApiStatus st = p.CheckSettingWrite("xfer:destination-directory", 0, dd);
         assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
         assert(strstr(st.message, "!id") == 0 && strstr(st.message, canon) == 0);

         xstring text;
         text.setf("a%sb", bad_suffix[i]);
         st = p.CheckSettingWrite("ftp:anon-user", 0, text);
         assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
         assert(strstr(st.message, "!id") == 0);
         st = p.CheckSettingWrite("net:max-retries", 0, text);
         assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);

         xstring closure;
         closure.setf("host%s", bad_suffix[i]);
         st = p.CheckSettingWrite("net:max-retries", closure, "5");
         assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
         assert(strstr(st.message, "!id") == 0);
         // a closure with a control character is refused even when the write is an unset
         st = p.CheckSettingWrite("net:max-retries", closure, 0);
         assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      }
   }
   // NULL (unset), empty, ordinary values and UTF-8 bytes (>= 0x80, negative as signed char) work
   for(size_t pi = 0; pi < 2; pi++) {
      const ApiPolicy &p = *policies[pi];
      assert(p.CheckSettingWrite("ftp:anon-user", 0, 0).ok());
      assert(p.CheckSettingWrite("ftp:anon-user", 0, "").ok());
      assert(p.CheckSettingWrite("ftp:anon-user", "host.example", "lftp> ").ok());
      assert(p.CheckSettingWrite("ftp:anon-user", 0, "caf\xc3\xa9 \xe2\x82\xac").ok());
      xstring dd;
      dd.setf("%s/caf\xc3\xa9", canon);
      assert(p.CheckSettingWrite("xfer:destination-directory", 0, dd).ok());
      assert(p.CheckSettingWrite("cmd:time-style", 0, "%b %e  %Y|%b %e %H:%M").ok());
   }

   assert(rmdir(canon) == 0);
   free(canon);
}

int main(int argc, char **argv) {
   static char fallback_prog[] = "api-policy";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   test_error_mapping();
   test_tier_classification_and_seal();
   test_local_path_confinement();
   test_redaction();
   test_redaction_delimiters_and_nested();
   test_redaction_schemeless_and_slash();
   test_redaction_long_text();
   test_protocol_allowlist_and_dlopen_traversal_guard();
   test_redact_embedded_urls();
   test_cache_forget_site();
   test_cache_is_directory_does_not_pool_clones();
   test_redirect_restriction_is_inherited();
   test_server_text_does_not_expand_local_aliases();
   test_core_structured_helpers();   // ends with FileAccess::ClassCleanup()
   test_check_host_and_default_protocol();
   test_control_characters_in_setting_writes();
   return 0;
}
