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
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "configmake.h"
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
#include "misc.h"
#include "url.h"
#include "private-home.h"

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
   // an alias is resolved before; its own name is not listed
   assert(ApiPolicy::ClassifySetting("xfer:log-file") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("log:enabled") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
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
   assert(ApiPolicy::ClassifySetting("xfer:verify") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("ftp:proxy") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("dns:name") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("ftp:retry-530") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("http:authorization") == LFTP_API_TIER_1_SAFE);
   assert(ApiPolicy::ClassifySetting("net:no-such-setting") == LFTP_API_TIER_3_HOST_EXEC);

   ApiPolicy p;
   assert(!p.IsSealed());
   assert(!p.AllowsTlsTrustMutation());
   assert(!p.AllowsHostExec());
   assert(!p.AllowsLoginRouting());
   p.Seal();
   assert(p.IsSealed());

   assert(!p.SetAllowHostExec(true).ok());
   assert(p.SetAllowHostExec(true).code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.SetAllowTlsTrustMutation(true).code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.SetAllowLoginRouting(true).code == LFTP_API_ERR_POLICY_DENIED);
   assert(!p.AllowsLoginRouting());
   assert(p.ClearAllowedLocalDirs().code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.AddAllowedLocalDir("/tmp").code == LFTP_API_ERR_POLICY_DENIED);

   assert(p.CheckSettingWrite("sftp:connect-program", 0, "/bin/evil").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("ssl:verify-certificate", 0, "no").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("fish:use-list-marker", "host", "no").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("api:token-file", 0, "/tmp/tok").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("net:max-retries", 0, "5").ok());
   assert(p.CheckSettingWrite("xfer:destination-directory", 0, "").ok());
   assert(p.CheckSettingWrite("http:proxy", 0, "http://proxy.example:3128").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingAccess("http:authorization").ok());
   assert(p.NeedsHostClosure("http:authorization") && p.NeedsHostClosure("http:cookie")
          && p.NeedsHostClosure("ftp:acct") && !p.NeedsHostClosure("ftp:anon-pass"));

   ApiPolicy unlocked;
   assert(unlocked.SetAllowTlsTrustMutation(true).ok());
   assert(unlocked.SetAllowHostExec(true).ok());
   assert(unlocked.SetAllowLoginRouting(true).ok());
   unlocked.Seal();
   assert(unlocked.AllowsLoginRouting());
   assert(!unlocked.NeedsHostClosure("http:authorization"));
   assert(unlocked.CheckSettingWrite("http:proxy", 0, "http://proxy.example:3128").ok());
   assert(unlocked.CheckSettingWrite("ftp:retry-530", 0, "x").code == LFTP_API_ERR_POLICY_DENIED);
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
   xstring sym_dang_in;     sym_dang_in.setf("%s/root/dangling_inside", base);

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
   assert(symlink("real_sub/no-such-target", sym_dang_in) == 0);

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

   // A link whose target is outside answers as any path outside does, whether the target is there or not
   ApiStatus st_out_dang = p.ValidateLocalPath(sym_dangling);
   assert(st_out_dang.code == LFTP_API_ERR_POLICY_DENIED);
   assert(st_out_dang.sys_errno == 0);
   assert(!strcmp(st_out_dang.message, "local path is outside allowed directories"));

   // Dangling symlink (leaf or intermediate) inside allowed_dir must FAIL with dangling-symlink error
   ApiStatus st_in_dang = p.ValidateLocalPath(sym_dang_in);
   assert(st_in_dang.code == LFTP_API_ERR_POLICY_DENIED);
   assert(st_in_dang.sys_errno == ENOENT);
   assert(strstr(st_in_dang.message, "dangling") != 0);
   xstring via_dangling; via_dangling.setf("%s/dangling_inside/pwn.txt", allowed_dir.get());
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

   assert(unlink(sym_dang_in) == 0);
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

// ---------------------------------------------------------------------------
// Local folders: none by default, refused places, names through a link, cost
// ---------------------------------------------------------------------------

static void join_to(xstring &out, const xstring &dir, const char *name)
{
   out.setf("%s/%s", dir.get(), name);
}

static const char *in(const xstring &dir, const char *name)
{
   xstring &buf = xstring::get_tmp(dir.get());
   return buf.append('/').append(name).get();
}

static void add_dir(const xstring &dir, const char *name)
{
   assert(mkdir(in(dir, name), 0700) == 0);
}

static void add_file(const xstring &dir, const char *name)
{
   int fd = open(in(dir, name), O_CREAT | O_EXCL | O_WRONLY, 0600);
   assert(fd >= 0);
   assert(close(fd) == 0);
}

static void add_link(const char *target, const xstring &dir, const char *name)
{
   assert(symlink(target, in(dir, name)) == 0);
}

// Removes a tree without ever following a symlink. Test clean-up only.
static void remove_tree(const char *path)
{
   struct stat st;
   if(lstat(path, &st) != 0)
      return;
   if(!S_ISDIR(st.st_mode)) {
      (void)unlink(path);
      return;
   }
   DIR *d = opendir(path);
   if(d) {
      while(struct dirent *e = readdir(d)) {
         if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
         xstring child;
         child.setf("%s/%s", path, e->d_name);
         remove_tree(child);
      }
      closedir(d);
   }
   (void)rmdir(path);
}

// A directory of its own, by its real path.
static void new_base(xstring &base)
{
   char tmpl[] = "/tmp/lftp-api-lf-XXXXXX";
   assert(mkdtemp(tmpl) != 0);
   char *real = realpath(tmpl, 0);
   assert(real != 0);
   base.set(real);
   free(real);
}

// Keeps the variables that name lftp's directories and puts them back.
class EnvGuard {
   enum { COUNT = 5 };
   char *saved[COUNT];
   static const char *Name(int i)
   {
      static const char *const names[COUNT] = { "HOME", "LFTP_HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME",
                                                "XDG_CACHE_HOME" };
      return names[i];
   }
   EnvGuard(const EnvGuard &);
   EnvGuard &operator=(const EnvGuard &);
public:
   static void Set(const char *name, const char *value)
   {
      if(value)
         assert(setenv(name, value, 1) == 0);
      else
         assert(unsetenv(name) == 0);
   }
   // Only HOME stays, with the value given (0: none).
   static void Only(const char *home)
   {
      for(int i = 1; i < COUNT; i++)
         Set(Name(i), 0);
      Set("HOME", home);
   }
   EnvGuard()
   {
      for(int i = 0; i < COUNT; i++) {
         const char *v = getenv(Name(i));
         saved[i] = v ? strdup(v) : 0;
      }
   }
   ~EnvGuard()
   {
      for(int i = 0; i < COUNT; i++) {
         Set(Name(i), saved[i]);
         free(saved[i]);
      }
   }
};

static bool names_the_call(const lftp_api::ApiStatus &st)
{
   return st.code == LFTP_API_ERR_POLICY_DENIED && st.message.get()
      && strstr(st.message, "lftp_api_policy_add_allowed_local_dir") != 0;
}

static void test_no_default_root() {
   using namespace lftp_api;
   ApiPolicy p;
   assert(p.AllowedLocalDirCount() == 0);
   assert(p.FirstAllowedLocalDir() == 0);
   char *cwd = getcwd(0, 0);
   assert(cwd != 0);
   assert(p.ContainingRoot(cwd) == 0);
   assert(names_the_call(p.ValidateLocalPath(cwd)));
   free(cwd);
   assert(names_the_call(p.ValidateLocalPath("some/relative")));
   assert(names_the_call(p.ValidateLocalPath("/etc/passwd")));
   assert(names_the_call(p.CheckSettingWrite("xfer:destination-directory", 0, "/tmp")));
   assert(p.ValidateLocalPath("").code == LFTP_API_ERR_INVALID_ARGUMENT);
}

// The home which the password database names, when a test asks for one; the
// program's getpwuid() is this one, so that the library sees it too. A fully
// static musl link may see it as a second definition of getpwuid().
static const char *fake_pw_dir;

extern "C" struct passwd *getpwuid(uid_t uid)
{
   static struct passwd entry;
   static char buf[16384];
   struct passwd *found = 0;
   const int err = getpwuid_r(uid, &entry, buf, sizeof(buf), &found);
   if(fake_pw_dir) {
      if(err || !found) {
         memset(&entry, 0, sizeof(entry));
         entry.pw_uid = uid;
      }
      entry.pw_dir = const_cast<char *>(fake_pw_dir);
      return &entry;
   }
   return err ? 0 : found;
}

static const char *password_home()
{
   struct passwd *pw = getpwuid(getuid());
   return pw && pw->pw_dir && pw->pw_dir[0] == '/' ? pw->pw_dir : 0;
}

static bool listed(const StringSet &set, const char *want)
{
   for(int i = 0; i < set.Count(); i++)
      if(!strcmp(set[i], want))
         return true;
   return false;
}

static void expect_refused(const char *dir, const char *secret_part)
{
   using namespace lftp_api;
   ApiPolicy p;
   assert(p.SetAllowHostExec(true).ok());   // no switch turns the refusal off
   assert(p.SetAllowTlsTrustMutation(true).ok());
   const ApiStatus st = p.AddAllowedLocalDir(dir);
   if(st.code != LFTP_API_ERR_INVALID_ARGUMENT) {
      (void)fprintf(stderr, "not refused: %s (code %d)\n", dir, static_cast<int>(st.code));
      abort();
   }
   assert(p.AllowedLocalDirCount() == 0);
   assert(strstr(st.message, secret_part) == 0);   // the text names no path
}

static void expect_accepted(const char *dir)
{
   using namespace lftp_api;
   ApiPolicy p;
   const ApiStatus st = p.AddAllowedLocalDir(dir);
   if(!st.ok()) {
      (void)fprintf(stderr, "refused: %s (%s)\n", dir, st.message.get());
      abort();
   }
   assert(p.AllowedLocalDirCount() == 1);
}

// The body of `api-policy --lftp-dirs`, in a process of its own since lftp
// remembers its answers: what lftp itself uses for its three directories is in
// the list that was made just before.
static const char *self_path;   // never freed: the children start it

static int lftp_dirs_child(const char *what)
{
   using namespace lftp_api;
   char *work = getcwd(0, 0);
   assert(work != 0);
   const char *home = getenv("HOME");
   StringSet homes, trees;
   ApiPolicy::ForbiddenLocalDirs(homes, trees);
   int missing = 0;
   const char *const fixed[] = { "/proc", "/sys", "/dev", SYSCONFDIR };
   for(size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
      if(!listed(trees, fixed[i])) {
         (void)fprintf(stderr, "%s: %s is not listed\n", what, fixed[i]);
         missing++;
      }
   const char *pw_home = password_home();
   if(pw_home) {
      static const char *const below[] = { ".ssh", ".lftp", ".config/lftp", ".local/share/lftp", ".cache/lftp" };
      if(!listed(homes, pw_home)) {
         (void)fprintf(stderr, "%s: the password database's home is not listed\n", what);
         missing++;
      }
      for(size_t i = 0; i < sizeof(below) / sizeof(below[0]); i++) {
         xstring want;
         want.setf("%s/%s", pw_home, below[i]);
         if(!listed(trees, want)) {
            (void)fprintf(stderr, "%s: %s is not listed\n", what, want.get());
            missing++;
         }
      }
   }
   // a HOME that is not absolute is no home
   if(home && home[0] != '/' && listed(homes, home))
      missing++;
   const char *const used[3] = { get_lftp_config_dir(), get_lftp_data_dir(), get_lftp_cache_dir() };
   for(int i = 0; i < 3; i++) {
      if(!used[i])
         continue;
      xstring abs;
      if(used[i][0] == '/')
         abs.set(used[i]);
      else
         abs.setf("%s/%s", work, used[i]);
      if(!listed(trees, abs)) {
         (void)fprintf(stderr, "%s: lftp uses %s, which is not listed\n", what, abs.get());
         missing++;
      }
   }
   free(work);
   return missing ? 1 : 0;
}

static void check_lftp_dirs_listed(const char *what, const char *work, const char *home,
                                   const char *const *vars)
{
   const pid_t pid = fork();
   assert(pid >= 0);
   if(pid == 0) {
      EnvGuard::Only(home);
      for(int i = 0; vars && vars[i]; i += 2)
         EnvGuard::Set(vars[i], vars[i + 1]);
      if(chdir(work) != 0)
         _exit(3);
      execl(self_path, self_path, "--lftp-dirs", what, static_cast<char *>(0));
      _exit(4);
   }
   int status = 0;
   assert(waitpid(pid, &status, 0) == pid);
   assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_refused_roots_list() {
   xstring base, work, h, lh, x, p, q, r;
   new_base(base);
   join_to(work, base, "work");
   assert(mkdir(work, 0700) == 0);
   join_to(h, base, "h");
   assert(mkdir(h, 0700) == 0);
   join_to(lh, base, "lh");
   assert(mkdir(lh, 0700) == 0);
   add_dir(work, "rel-lh");
   join_to(x, base, "x");
   assert(mkdir(x, 0700) == 0);
   join_to(p, x, "c");
   join_to(q, x, "d");
   join_to(r, x, "k");
   // lftp asks for its directories as it starts. As root it would make some below
   // "/" for an empty value, so those children are for other users.
   const bool unprivileged = geteuid() != 0;

   check_lftp_dirs_listed("plain home", work, h, 0);
   const char *const xdg[] = { "XDG_CONFIG_HOME", p, "XDG_DATA_HOME", q, "XDG_CACHE_HOME", r, 0 };
   check_lftp_dirs_listed("XDG", work, h, xdg);
   const char *const xdg_rel[] = { "XDG_CONFIG_HOME", "rc", "XDG_DATA_HOME", "rd", "XDG_CACHE_HOME", "rk", 0 };
   check_lftp_dirs_listed("relative XDG", work, h, xdg_rel);
   const char *const xdg_empty[] = { "XDG_CONFIG_HOME", "", "XDG_DATA_HOME", "", "XDG_CACHE_HOME", "", 0 };
   if(unprivileged)
      check_lftp_dirs_listed("empty XDG", work, h, xdg_empty);
   const char *const set_lh[] = { "LFTP_HOME", lh, "XDG_CONFIG_HOME", p, 0 };
   check_lftp_dirs_listed("LFTP_HOME", work, h, set_lh);
   const char *const rel_lh[] = { "LFTP_HOME", "rel-lh", 0 };
   check_lftp_dirs_listed("relative LFTP_HOME", work, h, rel_lh);
   const char *const no_lh[] = { "LFTP_HOME", "/nonexistent-lftp-home", 0 };
   check_lftp_dirs_listed("LFTP_HOME that is not there", work, h, no_lh);
   check_lftp_dirs_listed("relative HOME", work, "relhome", 0);
   if(unprivileged)
      check_lftp_dirs_listed("empty HOME", work, "", 0);
   check_lftp_dirs_listed("no HOME", work, 0, xdg);
   assert(mkdir(in(h, ".lftp"), 0700) == 0);
   check_lftp_dirs_listed("~/.lftp is there", work, h, 0);
   // An empty LFTP_HOME has no child: lftp then passes no name to stat(), which
   // the sanitizers stop at. It goes on as without the variable.
   {
      EnvGuard env;
      EnvGuard::Only(h);
      EnvGuard::Set("LFTP_HOME", "");
      StringSet homes, trees;
      lftp_api::ApiPolicy::ForbiddenLocalDirs(homes, trees);
      assert(listed(trees, in(h, ".config/lftp")));
      assert(listed(trees, in(h, ".local/share/lftp")));
      assert(listed(trees, in(h, ".cache/lftp")));
   }
   remove_tree(base);
}

// A link to `target` at `name` below the home; `target` is not there.
static void dangling(const xstring &base, const char *name, const char *target)
{
   const xstring to(target[0] == '.' ? target : in(base, target));
   add_link(to, base, name);
}

// Some forbidden place leads, through links, to vol/a/gone or below it, which is
// not there yet: what is above it is refused, and what is inside once it is.
static void check_leads_into_vol(const xstring &base)
{
   const xstring vol(in(base, "vol")), a(in(base, "vol/a")), side(in(base, "vol/side"));
   const xstring other(in(base, "vol/a/other"));
   expect_refused(vol, base);
   expect_refused(a, base);
   expect_accepted(side);
   expect_accepted(other);
   add_dir(base, "vol/a/gone");
   add_dir(base, "vol/a/gone/lftp");
   add_dir(base, "vol/a/gone/lftp/inner");
   expect_refused(vol, base);
   expect_refused(in(base, "vol/a/gone/lftp/inner"), base);
   expect_accepted(other);
}

static void behind_config(const xstring &base)
{
   dangling(base, "h/.config", "vol/a/gone");
   check_leads_into_vol(base);
}

static void behind_config_lftp(const xstring &base)
{
   add_dir(base, "h/.config");
   dangling(base, "h/.config/lftp", "vol/a/gone");
   check_leads_into_vol(base);
}

static void behind_ssh(const xstring &base)
{
   dangling(base, "h/.ssh", "vol/a/gone");
   check_leads_into_vol(base);
}

static void behind_dot_lftp(const xstring &base)
{
   dangling(base, "h/.lftp", "vol/a/gone");
   check_leads_into_vol(base);
}

static void behind_xdg(const xstring &base)
{
   dangling(base, "cfg", "vol/a/gone");
   EnvGuard::Set("XDG_CONFIG_HOME", in(base, "cfg"));
   check_leads_into_vol(base);
}

static void behind_lftp_home(const xstring &base)
{
   dangling(base, "lh", "vol/a/gone/");
   EnvGuard::Set("LFTP_HOME", in(base, "lh"));
   check_leads_into_vol(base);
}

static void behind_relative(const xstring &base)
{
   dangling(base, "h/.config", "../vol/a/gone");
   check_leads_into_vol(base);
}

// A relative target is read from the real directory of the link.
static void behind_relative_in_linked_dir(const xstring &base)
{
   add_dir(base, "deep");
   add_dir(base, "deep/er");
   add_dir(base, "deep/vol");
   add_dir(base, "deep/vol/a");
   add_link("deep/er", base, "via");
   dangling(base, "deep/er/cfg", "../vol/a/gone");
   EnvGuard::Set("XDG_CONFIG_HOME", in(base, "via/cfg"));
   expect_refused(in(base, "deep/vol"), base);
   expect_refused(in(base, "deep/vol/a"), base);
   expect_accepted(in(base, "vol"));   // where the text would lead
}

static void behind_two_links(const xstring &base)
{
   add_link("two", base, "one");
   dangling(base, "two", "vol/a/gone");
   add_link(in(base, "one"), base, "h/.ssh");
   check_leads_into_vol(base);
}

// `n` links, one after another, behind ~/.ssh.
static void chain_to_vol(const xstring &base, int n)
{
   xstring name("h/.ssh");
   for(int i = 1; i < n; i++) {
      xstring next;
      next.setf("c%d", i);
      const xstring to(in(base, next));
      add_link(to, base, name);
      name.set(next);
   }
   dangling(base, name, "vol/a/gone");
}

static void behind_40_links(const xstring &base)
{
   chain_to_vol(base, 40);
   check_leads_into_vol(base);
}

// What cannot be followed to its end refuses every folder, and the text says so.
static void expect_unfollowable(const char *dir, const char *secret_part)
{
   using namespace lftp_api;
   ApiPolicy p;
   const ApiStatus st = p.AddAllowedLocalDir(dir);
   if(st.code != LFTP_API_ERR_INVALID_ARGUMENT || !strstr(st.message, "cannot be followed")) {
      (void)fprintf(stderr, "not reported as unfollowable: %s (%s)\n", dir, st.ok() ? "added" : st.message.get());
      abort();
   }
   assert(p.AllowedLocalDirCount() == 0);
   assert(strstr(st.message, secret_part) == 0);
}

static void behind_41_links(const xstring &base)
{
   chain_to_vol(base, 41);
   expect_unfollowable(in(base, "vol/side"), base);
}

static void behind_loop(const xstring &base)
{
   add_link(".config", base, "h/.config");
   expect_unfollowable(in(base, "vol/side"), base);
}

static void behind_loop_of_two(const xstring &base)
{
   add_link("l2", base, "l1");
   add_link("l1", base, "l2");
   add_link(in(base, "l1"), base, "h/.ssh");
   expect_unfollowable(in(base, "vol/side"), base);
}

// A place leads through srv/cfg, a link, to mnt/cfg: the directory which holds
// that link is refused like the one which holds the end, whether the end is
// there or not. Their other directories are accepted, as is one below the home.
static void check_middle_link(const xstring &base)
{
   add_dir(base, "h/docs");
   for(int there = 0; there < 2; there++) {
      if(there)
         add_dir(base, "mnt/cfg");
      expect_refused(in(base, "srv"), base);
      expect_refused(in(base, "mnt"), base);
      expect_accepted(in(base, "srv/other"));
      expect_accepted(in(base, "mnt/other"));
      expect_accepted(in(base, "h/docs"));
      expect_accepted(in(base, "vol"));
   }
   expect_refused(in(base, "srv/cfg"), base);
}

static void middle_dirs(const xstring &base)
{
   static const char *const dirs[] = { "srv", "srv/other", "mnt", "mnt/other" };
   for(size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
      add_dir(base, dirs[i]);
}

static void srv_to_mnt(const xstring &base)
{
   middle_dirs(base);
   add_link(in(base, "mnt/cfg"), base, "srv/cfg");
}

static void middle_config(const xstring &base)
{
   srv_to_mnt(base);
   add_link(in(base, "srv/cfg"), base, "h/.config");
   check_middle_link(base);
}

static void middle_ssh(const xstring &base)
{
   srv_to_mnt(base);
   add_link(in(base, "srv/cfg"), base, "h/.ssh");
   check_middle_link(base);
}

static void middle_lftp_home(const xstring &base)
{
   srv_to_mnt(base);
   add_link(in(base, "srv/cfg"), base, "lh");
   EnvGuard::Set("LFTP_HOME", in(base, "lh"));
   check_middle_link(base);
}

static void middle_relative(const xstring &base)
{
   middle_dirs(base);
   add_link("../mnt/cfg", base, "srv/cfg");
   add_link("../srv/cfg", base, "h/.ssh");
   check_middle_link(base);
}

// The middle link is a directory on the way, not the last name of the target.
static void middle_directory(const xstring &base)
{
   srv_to_mnt(base);
   add_link(in(base, "srv/cfg/keys"), base, "h/.ssh");
   check_middle_link(base);
}

// HOME itself is a link to a link to the home.
static void middle_home(const xstring &base)
{
   middle_dirs(base);
   add_dir(base, "h/docs");
   add_link(in(base, "h"), base, "srv/cfg");
   add_link(in(base, "srv/cfg"), base, "hl");
   EnvGuard::Only(in(base, "hl"));
   expect_refused(in(base, "srv"), base);
   expect_refused(in(base, "h"), base);
   expect_accepted(in(base, "srv/other"));
   expect_accepted(in(base, "h/docs"));
   expect_accepted(in(base, "hl/docs"));
   expect_accepted(in(base, "vol"));
}

// Runs one environment in a child of its own, with HOME at base/h; 1 if it failed.
static int in_child(const char *what, void (*check)(const xstring &))
{
   xstring base;
   new_base(base);
   add_dir(base, "h");
   add_dir(base, "vol");
   add_dir(base, "vol/a");
   add_dir(base, "vol/a/other");
   add_dir(base, "vol/side");
   (void)fflush(0);
   const pid_t pid = fork();
   assert(pid >= 0);
   if(pid == 0) {
      EnvGuard::Only(in(base, "h"));
      check(base);
      _exit(0);
   }
   int status = 0;
   assert(waitpid(pid, &status, 0) == pid);
   const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
   if(!ok)
      (void)fprintf(stderr, "failed: %s\n", what);
   remove_tree(base);
   return ok ? 0 : 1;
}

static void test_refused_behind_dangling_links()
{
   static const struct { const char *what; void (*check)(const xstring &); } cases[] = {
      { "~/.config", behind_config },
      { "~/.config/lftp", behind_config_lftp },
      { "~/.ssh", behind_ssh },
      { "~/.lftp", behind_dot_lftp },
      { "XDG_CONFIG_HOME", behind_xdg },
      { "LFTP_HOME", behind_lftp_home },
      { "relative target", behind_relative },
      { "relative target in a linked directory", behind_relative_in_linked_dir },
      { "two links", behind_two_links },
      { "40 links", behind_40_links },
      { "41 links", behind_41_links },
      { "loop", behind_loop },
      { "loop of two", behind_loop_of_two },
      { "middle link of ~/.config", middle_config },
      { "middle link of ~/.ssh", middle_ssh },
      { "middle link of LFTP_HOME", middle_lftp_home },
      { "relative middle link", middle_relative },
      { "middle link which is a directory", middle_directory },
      { "middle link of HOME", middle_home },
   };
   int failed = 0;
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
      failed += in_child(cases[i].what, cases[i].check);
   assert(failed == 0);
}

// An empty or relative home of the password database is no home, but lftp makes
// its directories below it, so those are listed.
static void odd_password_home(const xstring &base)
{
   static const char *const odd[] = { "", "rel/pw" };
   static const char *const below[] = { ".lftp", ".config/lftp", ".local/share/lftp", ".cache/lftp" };
   assert(chdir(base) == 0);
   EnvGuard::Only(0);
   for(size_t i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
      fake_pw_dir = odd[i];
      StringSet homes, trees;
      lftp_api::ApiPolicy::ForbiddenLocalDirs(homes, trees);
      for(size_t k = 0; k < sizeof(below) / sizeof(below[0]); k++) {
         xstring want;
         if(*odd[i])
            want.setf("%s/%s/%s", base.get(), odd[i], below[k]);
         else
            want.setf("/%s", below[k]);
         if(!listed(trees, want)) {
            (void)fprintf(stderr, "password home '%s': %s is not listed\n", odd[i], want.get());
            _exit(1);
         }
      }
      assert(homes.Count() == 0);
   }
}

static void test_refused_roots() {
   using namespace lftp_api;
   test_refused_roots_list();
   test_refused_behind_dangling_links();
   assert(in_child("odd password home", odd_password_home) == 0);

   xstring base, home, p;
   new_base(base);
   join_to(home, base, "home");
   assert(mkdir(home, 0700) == 0);
   add_dir(home, ".ssh");
   add_dir(home, ".ssh/keys");
   add_dir(home, "docs");
   add_dir(home, ".config");
   add_dir(home, ".config/other");
   add_dir(home, ".local");
   add_dir(home, ".local/share");
   add_dir(home, ".local/share/other");
   add_dir(home, ".local/bin");
   add_dir(home, ".cache");
   add_dir(base, "elsewhere");
   add_link(in(base, "elsewhere"), home, ".ssh/out");

   EnvGuard env;
   EnvGuard::Only(home);

   // the root of the file system, a home and everything above it
   expect_refused("/", base);
   expect_refused(base, base);
   expect_refused(home, base);
   expect_refused(in(base, "home/docs/.."), base);
   expect_accepted(in(home, "docs"));

   // ~/.ssh and lftp's directories: the place, what it holds, what holds it.
   // None of lftp's directories is there yet.
   expect_refused(in(home, ".ssh"), base);
   expect_refused(in(home, ".ssh/keys"), base);
   expect_refused(in(home, ".config"), base);
   expect_refused(in(home, ".local"), base);
   expect_refused(in(home, ".local/share"), base);
   expect_refused(in(home, ".cache"), base);
   expect_accepted(in(home, ".config/other"));
   expect_accepted(in(home, ".local/share/other"));
   expect_accepted(in(home, ".local/bin"));
   // by its text inside ~/.ssh, though it leads elsewhere
   expect_refused(in(home, ".ssh/out"), base);
   expect_accepted(in(base, "elsewhere"));
   // a relative name is read from the process's directory
   {
      char *cwd = getcwd(0, 0);
      assert(cwd != 0 && chdir(home) == 0);
      expect_refused(".ssh", base);
      expect_accepted("docs");
      assert(chdir(cwd) == 0);
      free(cwd);
   }

   // the fixed places
   static const char *const fixed[] = { "/proc", "/sys", "/dev", SYSCONFDIR };
   for(size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
      struct stat st;
      if(stat(fixed[i], &st) == 0)
         expect_refused(fixed[i], fixed[i]);
   }

   // the home of the password database counts besides $HOME
   const char *pw_home = password_home();
   struct stat st;
   if(pw_home && stat(pw_home, &st) == 0 && S_ISDIR(st.st_mode)) {
      expect_refused(pw_home, pw_home);
      xstring above(pw_home);
      char *slash = strrchr(above.get_non_const(), '/');
      xstring parent;
      parent.nset(above.get(), slash == above.get() ? 1 : static_cast<int>(slash - above.get()));
      expect_refused(parent, pw_home);
   }

   // a link on the way to a forbidden place: its real path is refused too
   add_dir(base, "data");
   add_dir(base, "data/cfg");
   add_dir(base, "data/keys");
   add_dir(base, "home2");
   add_link(in(base, "data/cfg"), base, "home2/.config");
   add_link(in(base, "data/keys"), base, "home2/.ssh");
   EnvGuard::Only(in(base, "home2"));
   expect_refused(in(base, "data"), base);
   expect_refused(in(base, "data/cfg"), base);
   expect_refused(in(base, "data/keys"), base);
   expect_refused(in(base, "home2/.ssh"), base);

   // a home reached through a link, and a folder given through a link to one
   add_link(in(base, "home"), base, "homelink");
   EnvGuard::Only(in(base, "homelink"));
   expect_refused(home, base);
   expect_refused(in(home, ".ssh"), base);
   EnvGuard::Only(home);
   expect_refused(in(base, "homelink"), base);

   // XDG_* and LFTP_HOME, each read as lftp reads it
   add_dir(base, "xdg");
   add_dir(base, "xdg/lftp");
   add_dir(base, "xdg/other");
   add_dir(base, "lh");
   add_dir(base, "lh/sub");
   static const char *const xdg_names[] = { "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME" };
   for(size_t i = 0; i < sizeof(xdg_names) / sizeof(xdg_names[0]); i++) {
      EnvGuard::Only(home);
      EnvGuard::Set(xdg_names[i], in(base, "xdg"));
      expect_refused(in(base, "xdg"), base);
      expect_refused(in(base, "xdg/lftp"), base);
      expect_accepted(in(base, "xdg/other"));
      expect_refused(in(home, ".config"), base);   // the default stays a possible place
   }
   EnvGuard::Only(home);
   EnvGuard::Set("LFTP_HOME", in(base, "lh"));
   expect_refused(in(base, "lh"), base);
   expect_refused(in(base, "lh/sub"), base);
   expect_refused(in(home, ".config"), base);

   // a HOME that is unset, empty or not absolute counts as unset
   static const char *const no_home[] = { 0, "", "relative/home" };
   for(size_t i = 0; i < sizeof(no_home) / sizeof(no_home[0]); i++) {
      EnvGuard::Only(no_home[i]);
      expect_accepted(in(home, "docs"));
      if(pw_home && stat(pw_home, &st) == 0 && S_ISDIR(st.st_mode))
         expect_refused(pw_home, pw_home);
   }
   remove_tree(base);
}

static const char *real_of(const lftp_api::ApiPolicy &p, const char *path, xstring_c &canon)
{
   canon.set(0);
   const lftp_api::ApiStatus st = p.ValidateLocalPath(path, &canon);
   if(!st.ok())
      return "";
   return canon.get();
}

static bool is_outside(const lftp_api::ApiStatus &st)
{
   return st.code == LFTP_API_ERR_POLICY_DENIED && st.sys_errno == 0
      && !strcmp(st.message, "local path is outside allowed directories");
}

static void test_root_through_link() {
   using namespace lftp_api;
   xstring base, data, b;
   new_base(base);
   add_dir(base, "big");
   add_dir(base, "big/data");
   add_dir(base, "big/other");
   add_file(base, "big/data/f");
   add_dir(base, "home");
   add_dir(base, "home/private");
   join_to(data, base, "big/data");
   add_link(data, base, "home/data");
   add_link(data, base, "home/second");
   add_link("data", base, "big/unadded");

   xstring_c canon;
   xstring want_f;
   want_f.setf("%s/f", data.get());
   {
      ApiPolicy p;
      b.set(in(base, "home//./data/"));   // the text is normalised
      assert(p.AddAllowedLocalDir(b).ok());
      assert(p.AllowedLocalDirCount() == 1 && !strcmp(p.AllowedLocalDirAt(0), data));
      assert(!strcmp(real_of(p, in(base, "home/data"), canon), data));
      assert(!strcmp(real_of(p, in(base, "home/data/f"), canon), want_f));
      assert(!strcmp(real_of(p, in(base, "home/./data//f"), canon), want_f));
      assert(!strcmp(real_of(p, in(base, "big/data/f"), canon), want_f));
      // nothing else beside it, and only at a component border
      assert(is_outside(p.ValidateLocalPath(in(base, "home"))));
      assert(is_outside(p.ValidateLocalPath(in(base, "home/private"))));
      assert(is_outside(p.ValidateLocalPath(in(base, "home/datax"))));
      // links nobody added lie outside
      assert(is_outside(p.ValidateLocalPath(in(base, "home/second"))));
      assert(is_outside(p.ValidateLocalPath(in(base, "home/second/f"))));
      assert(is_outside(p.ValidateLocalPath(in(base, "big/unadded/f"))));
      // the same folder under a second name keeps both
      assert(p.AddAllowedLocalDir(in(base, "home/second")).ok());
      assert(p.AllowedLocalDirCount() == 1);
      assert(!strcmp(real_of(p, in(base, "home/second/f"), canon), want_f));
      assert(!strcmp(real_of(p, in(base, "home/data/f"), canon), want_f));
      // the real path is the one from the time of adding
      assert(unlink(in(base, "home/data")) == 0);
      add_link(in(base, "home/private"), base, "home/data");
      assert(!strcmp(real_of(p, in(base, "home/data/f"), canon), want_f));
      assert(unlink(in(base, "home/data")) == 0);
      add_link(data, base, "home/data");
      // cleared with the folders
      assert(p.ClearAllowedLocalDirs().ok());
      assert(p.AddAllowedLocalDir(data).ok());
      assert(is_outside(p.ValidateLocalPath(in(base, "home/data/f"))));
   }
   // a relative text, or one with "..", is not kept
   {
      ApiPolicy p;
      char *cwd = getcwd(0, 0);
      assert(cwd != 0 && chdir(in(base, "home")) == 0);
      assert(p.AddAllowedLocalDir("data").ok());
      assert(chdir(cwd) == 0);
      free(cwd);
      assert(p.AddAllowedLocalDir(in(base, "home/private/../data")).ok());
      assert(is_outside(p.ValidateLocalPath(in(base, "home/data/f"))));
      assert(!strcmp(real_of(p, in(base, "big/data/f"), canon), want_f));
   }
   // of two texts that match, the longest wins
   {
      add_dir(base, "r1");
      add_dir(base, "r2");
      add_link(in(base, "r2"), base, "r1/inner");
      add_link(in(base, "r1"), base, "name");
      ApiPolicy p;
      assert(p.AddAllowedLocalDir(in(base, "name")).ok());
      assert(p.AddAllowedLocalDir(in(base, "name/inner")).ok());
      assert(unlink(in(base, "r1/inner")) == 0);
      add_dir(base, "r1/inner");
      xstring want;
      want.setf("%s/r2/x", base.get());
      assert(!strcmp(real_of(p, in(base, "name/inner/x"), canon), want));
      want.setf("%s/r1/innerx", base.get());
      assert(!strcmp(real_of(p, in(base, "name/innerx"), canon), want));
   }
   // an absolute link target may use a folder's given name too
   {
      add_link(in(base, "home/data/f"), base, "big/data/by-name");
      add_link(in(base, "home/second/f"), base, "big/data/by-other-name");
      ApiPolicy p;
      assert(p.AddAllowedLocalDir(in(base, "home/data")).ok());
      assert(!strcmp(real_of(p, in(base, "home/data/by-name"), canon), want_f));
      assert(is_outside(p.ValidateLocalPath(in(base, "home/data/by-other-name"))));
   }
   remove_tree(base);
}

static unsigned long walk_cost(const lftp_api::ApiPolicy &p, const char *path, lftp_api::ApiStatus *st = 0)
{
   const unsigned long before = lftp_api::ApiPolicy::walk_syscalls;
   const lftp_api::ApiStatus got = p.ValidateLocalPath(path);
   if(st)
      *st = got;
   return lftp_api::ApiPolicy::walk_syscalls - before;
}

static unsigned long components(const char *path)
{
   unsigned long n = 0;
   for(const char *p = path; *p; p++)
      if(*p == '/' && p[1] && p[1] != '/')
         n++;
   return n;
}

static int lowest_free_fd()
{
   const int fd = open("/dev/null", O_RDONLY);
   assert(fd >= 0);
   assert(close(fd) == 0);
   return fd;
}

static bool is_dangling(const lftp_api::ApiStatus &st, int err)
{
   return st.code == LFTP_API_ERR_POLICY_DENIED && st.sys_errno == err
      && !strcmp(st.message, "dangling or unresolvable symlink in local path");
}

static void test_path_cost() {
   using namespace lftp_api;
   xstring base, root, path, t;
   new_base(base);
   add_dir(base, "root");
   add_dir(base, "outside");
   add_dir(base, "outside/a");
   add_dir(base, "outside/a/b");
   add_dir(base, "outside/a/b/c");
   add_file(base, "outside/a/b/c/f");
   join_to(root, base, "root");
   add_dir(root, "d1");
   add_dir(root, "d1/d2");
   add_dir(root, "d1/d2/d3");
   add_file(root, "d1/d2/d3/f");
   ApiPolicy p;
   assert(p.AddAllowedLocalDir(root).ok());

   const int free_fd = lowest_free_fd();
   ApiStatus st;

   // 256 components at most; "." and empty ones are not counted
   path.set(root);
   for(unsigned long i = components(root); i < 256; i++)
      path.append("/x");
   assert(p.ValidateLocalPath(path).ok());
   t.set(path);
   t.append("//./.");
   assert(p.ValidateLocalPath(t).ok());
   path.append("/x");
   assert(p.ValidateLocalPath(path).code == LFTP_API_ERR_INVALID_ARGUMENT);

   // every existing component once, at most 4 system calls for each
   path.set(in(root, "d1/d2/d3/f"));
   const unsigned long n = components(path);
   const unsigned long calls = walk_cost(p, path, &st);
   assert(st.ok());
   if(calls < n || calls > 4 * n) {
      (void)fprintf(stderr, "walk: %lu system calls for %lu components\n", calls, n);
      abort();
   }
   // missing components cost nothing more
   path.set(in(root, "d1/d2/d3/no/such/deep/tail"));
   assert(walk_cost(p, path, &st) <= 4 * n && st.ok());

   // nothing below a directory that neither is in a folder nor above one is looked at
   assert(walk_cost(p, "/no-such-top/a/b", &st) <= 2 && is_outside(st));
   const unsigned long missing = walk_cost(p, in(base, "nothing"), &st);
   assert(is_outside(st));
   static const char *const out[] = { "outside", "outside/a", "outside/a/b/c", "outside/a/b/c/f",
                                      "outside/a/b/c/f/x", "outside/a/none", "nothing/a/b" };
   for(size_t i = 0; i < sizeof(out) / sizeof(out[0]); i++) {
      assert(walk_cost(p, in(base, out[i]), &st) == missing);
      assert(is_outside(st));
   }

   // the same for a link target
   add_link(in(base, "outside"), root, "out-short");
   add_link(in(base, "outside/a/b/c/f"), root, "out-there");
   add_link(in(base, "outside/a/b/no/f"), root, "out-gone");
   const unsigned long short_cost = walk_cost(p, in(root, "out-short"), &st);
   assert(is_outside(st));
   assert(walk_cost(p, in(root, "out-there"), &st) == short_cost && is_outside(st));
   assert(walk_cost(p, in(root, "out-gone"), &st) == short_cost && is_outside(st));
   assert(is_outside(p.ValidateLocalPath(in(root, "out-short/a/b"))));

   // links inside the folders that stay inside work
   xstring_c canon;
   xstring want;
   want.setf("%s/d1/d2/d3/f", root.get());
   add_link("d1/d2", root, "rel");
   add_link(in(root, "d1"), root, "abs");
   add_link("../d1/d2", root, "d1/up");
   add_link("../../root/d1", root, "d1/out-and-back");
   assert(!strcmp(real_of(p, in(root, "rel/d3/f"), canon), want));
   assert(!strcmp(real_of(p, in(root, "abs/d2/d3/f"), canon), want));
   assert(!strcmp(real_of(p, in(root, "d1/up/d3/f"), canon), want));
   assert(!strcmp(real_of(p, in(root, "d1/out-and-back/d2/d3/f"), canon), want));

   // the codes and texts of what is inside
   add_link("d1/none", root, "dang");
   add_link("d1/d2/d3/f/", root, "slash");
   add_link("d1/d2/d3/f/x", root, "through-file");
   add_link("d1/d2/d3/f", root, "to-file");
   assert(is_dangling(p.ValidateLocalPath(in(root, "dang")), ENOENT));
   assert(is_dangling(p.ValidateLocalPath(in(root, "dang/x")), ENOENT));
   assert(is_dangling(p.ValidateLocalPath(in(root, "slash")), ENOTDIR));
   assert(is_dangling(p.ValidateLocalPath(in(root, "through-file")), ENOTDIR));
   assert(p.ValidateLocalPath(in(root, "to-file")).ok());
   st = p.ValidateLocalPath(in(root, "to-file/x"));
   assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT && st.sys_errno == ENOTDIR);
   st = p.ValidateLocalPath(in(root, "d1/d2/d3/f/x"));
   assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT && st.sys_errno == ENOTDIR);
   xstring long_name(root.get());
   long_name.append('/');
   for(int i = 0; i < 300; i++)
      long_name.append('n');
   st = p.ValidateLocalPath(long_name);
   assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT && st.sys_errno == ENAMETOOLONG);

   // a fifo is never opened for data
   assert(mkfifo(in(root, "pipe"), 0600) == 0);
   assert(p.ValidateLocalPath(in(root, "pipe")).ok());
   st = p.ValidateLocalPath(in(root, "pipe/x"));
   assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT && st.sys_errno == ENOTDIR);

   // at most 40 links
   add_link("d1", root, "l1");
   for(int i = 2; i <= 41; i++) {
      xstring name, target;
      name.setf("l%d", i);
      target.setf("l%d", i - 1);
      add_link(target, root, name);
   }
   assert(p.ValidateLocalPath(in(root, "l40/d2")).ok());
   assert(is_dangling(p.ValidateLocalPath(in(root, "l41/d2")), ELOOP));
   add_link("self", root, "self");
   assert(is_dangling(p.ValidateLocalPath(in(root, "self")), ELOOP));
   assert(is_dangling(p.ValidateLocalPath(in(root, "self/x")), ELOOP));

   // the limit of 256 holds for what is walked, link targets included
   xstring loops;
   for(int i = 0; i < 100; i++)
      loops.append("d1/../");
   loops.append("d1");
   add_link(loops, root, "long");
   assert(p.ValidateLocalPath(in(root, "long/d2")).ok());
   add_link("long/../long", root, "longer");
   assert(p.ValidateLocalPath(in(root, "longer")).code == LFTP_API_ERR_INVALID_ARGUMENT);

   // every directory that was opened is closed
   assert(lowest_free_fd() == free_fd);
   remove_tree(base);
}

// Below a directory without search permission: the code and text of a name which
// cannot be looked at, also behind a link. Root may search it all the same.
static void test_no_search_permission() {
   using namespace lftp_api;
   xstring base, root;
   new_base(base);
   add_dir(base, "root");
   join_to(root, base, "root");
   add_dir(root, "closed");
   add_file(root, "closed/f");
   add_link("closed/f", root, "peek");
   ApiPolicy p;
   assert(p.AddAllowedLocalDir(root).ok());
   assert(chmod(in(root, "closed"), 0) == 0);
   assert(p.ValidateLocalPath(in(root, "closed")).ok());
   static const char *const inside[] = { "closed/f", "closed/none", "closed/f/x" };
   for(size_t i = 0; i < sizeof(inside) / sizeof(inside[0]); i++) {
      const ApiStatus st = p.ValidateLocalPath(in(root, inside[i]));
      if(geteuid() == 0)
         assert(st.ok() || st.code == LFTP_API_ERR_POLICY_DENIED || st.code == LFTP_API_ERR_INVALID_ARGUMENT);
      else
         assert(st.code == LFTP_API_ERR_POLICY_DENIED && st.sys_errno == EACCES
                && !strcmp(st.message, "cannot inspect local path"));
   }
   const ApiStatus st = p.ValidateLocalPath(in(root, "peek"));
   if(geteuid() == 0)
      assert(st.ok() || is_dangling(st, EACCES));   // root may lack the capability
   else
      assert(is_dangling(st, EACCES));
   assert(chmod(in(root, "closed"), 0700) == 0);
   remove_tree(base);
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
   assert(dir_pol.FirstAllowedLocalDir() == 0);   // there is no default folder
   char dir_tmpl[] = "/tmp/lftp-api-first-XXXXXX";
   assert(mkdtemp(dir_tmpl) != 0);
   char *real_dir = realpath(dir_tmpl, 0);
   assert(real_dir != 0);
   assert(dir_pol.AddAllowedLocalDir(real_dir).ok());
   assert(!strcmp(dir_pol.FirstAllowedLocalDir(), real_dir));
   free(real_dir);
   assert(dir_pol.ClearAllowedLocalDirs().ok());
   assert(dir_pol.FirstAllowedLocalDir() == 0);
   assert(rmdir(dir_tmpl) == 0);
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
   assert(policy.SetAllowLoginRouting(true).ok());   // the proxy settings below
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
   private_home(argv);
   static char fallback_prog[] = "api-policy";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   if(argc == 3 && !strcmp(argv[1], "--lftp-dirs"))
      return lftp_dirs_child(argv[2]);
   self_path = realpath(program_name, 0);
   assert(self_path != 0);
   test_no_default_root();
   test_refused_roots();
   test_root_through_link();
   test_path_cost();
   test_no_search_permission();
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
