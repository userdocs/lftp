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
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "lftp/api.h"
#include "api/ApiStatus.h"
#include "api/ApiPolicy.h"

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
   assert(p.AddAllowedLocalDir(existing_f).code == LFTP_API_ERR_INVALID_ARGUMENT);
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

int main(int argc, char **argv) {
   static char fallback_prog[] = "api-policy";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   test_error_mapping();
   test_tier_classification_and_seal();
   test_local_path_confinement();
   test_redaction();
   return 0;
}
