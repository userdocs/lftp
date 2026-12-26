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

#ifndef API_POLICY_H
#define API_POLICY_H

#include "lftp/api.h"
#include "api/ApiStatus.h"
#include "StringSet.h"
#include "xstring.h"

namespace lftp_api {

// What a client may do with a setting. The settings lftp registers are listed in
// ApiPolicy.cc, one row each; a setting which is not listed is closed.
enum ApiSettingClass {
   API_SETTING_PLAIN,     // Tier 1: a client may write it
   API_SETTING_ROUTING,   // Tier 2: with api:allow-login-routing
   API_SETTING_TRUST,     // Tier 2: with api:allow-tls-trust-mutation
   API_SETTING_CLOSED,    // Tier 2: never; in lftp's own configuration only
   API_SETTING_HOST       // Tier 3: with api:allow-host-exec
};

// Why a listed setting can be missing from the registry.
enum {
   API_SETTING_SSL = 1,       // a build without TLS
   API_SETTING_OPENSSL = 2,   // a build without OpenSSL
   API_SETTING_DNSSEC = 4,    // a build without local DNSSEC validation
   API_SETTING_INET6 = 8,     // a build without IPv6
   API_SETTING_TORRENT = 16,  // registered by the torrent module
   API_SETTING_PROGRAM = 32   // registered by the lftp program only (src/lftp.cc)
};

struct ApiSettingRule {
   const char *name;       // canonical
   ApiSettingClass cls;
   unsigned flags;         // API_SETTING_SSL and so on
   long long min, max;     // bounds of a number; 0, 0: none
};

class ApiPolicy {
   bool sealed;
   bool allow_login_routing;
   bool allow_tls_trust_mutation;
   bool allow_host_exec;
   StringSet allowed_local_dirs;   // real paths
   // The other texts a folder was added by (dir_names[i] is one of the folder
   // dir_name_targets[i]).
   StringSet dir_names;
   StringSet dir_name_targets;
   StringSet name_places;   // where the links of those names are
   StringSet allowed_protocols;

   ApiPolicy(const ApiPolicy &);
   ApiPolicy &operator=(const ApiPolicy &);

   void AddDirName(const char *name, const char *canonical);
   void RewriteDirName(const char *abs_path, xstring &out) const;
   ApiStatus WalkLocalPath(const char *path, xstring &canonical) const;

public:
   ApiPolicy();
   ~ApiPolicy();

   void Seal();
   bool IsSealed() const { return sealed; }

   ApiStatus SetAllowTlsTrustMutation(bool allow);
   ApiStatus SetAllowHostExec(bool allow);
   ApiStatus SetAllowLoginRouting(bool allow);
   ApiStatus AddAllowedLocalDir(const char *dir_path);
   ApiStatus ClearAllowedLocalDirs();
   const char *FirstAllowedLocalDir() const;
   // Whether the absolute path is the allowed directory `canonical` itself, by its
   // real path or by a text it was added by.
   bool IsAllowedDirName(const char *abs_path, const char *canonical) const;
   // The folder which the absolute path is a name of, by a text it was added by
   // or by the real directory and last component of that text; 0 when none.
   // Owned by the policy.
   const char *FolderOfName(const char *abs_path) const;
   bool HasFolderNames() const { return dir_names.Count() > 0; }
   // What no change may remove or replace, nor a directory which holds it: the
   // allowed directories and the links which are names of one.
   int UnchangeableCount() const;
   const char *UnchangeableAt(int index) const;
   // What every local path answers while there is no allowed directory.
   static ApiStatus NoLocalDirError(const char *field);
   // The allowed directories, canonical, in the order they were added.
   int AllowedLocalDirCount() const;
   const char *AllowedLocalDirAt(int index) const;
   // The shortest (outermost) allowed directory that contains the canonical
   // path, or 0. Owned by the policy. Looks at the text only.
   const char *ContainingRoot(const char *canonical_path) const;
   ApiStatus ClearAllowedProtocols();
   ApiStatus AddAllowedProtocol(const char *proto);
   ApiStatus CheckProtocol(const char *proto) const;
   bool AllowsTlsTrustMutation() const { return allow_tls_trust_mutation; }
   bool AllowsHostExec() const { return allow_host_exec; }
   bool AllowsLoginRouting() const { return allow_login_routing; }

   // The places AddAllowedLocalDir() refuses, made absolute, as the environment
   // and the password database name them now (nothing is created or remembered):
   // `homes` and what is above them; `trees`, what they hold and what holds them.
   static void ForbiddenLocalDirs(StringSet &homes, StringSet &trees);
   // System calls made by the walk of ValidateLocalPath(). Tests read it.
   static unsigned long walk_syscalls;

   // The table of settings. A name is canonical: aliases and abbreviations are
   // resolved before. FindSettingRule() takes "api:" as a whole, closed; 0 when
   // the name is not listed.
   static int SettingRuleCount();
   static const ApiSettingRule *SettingRuleAt(int index);
   static const ApiSettingRule *FindSettingRule(const char *canonical_name);
   // The tier of the setting's class; Tier 3 for a setting which is not listed.
   static lftp_api_tier_t ClassifySetting(const char *canonical_name);
   static bool IsSecretSetting(const char *canonical_name);
   static bool IsUrlCredentialSetting(const char *canonical_name);

   // Whether a client may write this setting at all, whatever the closure and
   // the value: its class and the switches decide. CheckSettingWrite() asks
   // this first.
   ApiStatus CheckSettingAccess(const char *canonical_name) const;
   // Whether a write of this setting needs a closure which names one host: lftp
   // sends the login it holds to the hosts which the closure matches.
   bool NeedsHostClosure(const char *canonical_name) const;
   ApiStatus CheckSettingWrite(const char *canonical_name, const char *closure, const char *new_value) const;
   ApiStatus ValidateLocalPath(const char *input_path, xstring_c *canonical_out = 0) const;

   static ApiStatus CheckHost(const char *host);
   // "[v6]" or "[v6]:port" (raw text, not url::encode()d), `len` bytes: its
   // colons are the address's, not the start of a password.
   static bool IsIpv6Authority(const char *authority, size_t len);
   // The three Redact*() scans below do not recognise every password. For example
   // they leave one with a raw '/' that has nothing but digits before it
   // ("u:12/34@host", "u:/34@host"), which reads like a port and a path, as
   // "ftp://host:21/a@b" is, and one in a percent-encoded nested URL
   // ("ftp%3A%2F%2Fu%3Apw%40h").
   static void RedactUrl(const char *raw_url, xstring &out);
   static void RedactEmbeddedUrls(const char *raw_text, xstring &out);
   // As RedactEmbeddedUrls(), for one token (an operand, a file name) that was
   // url::encode()d with URL_PATH_UNSAFE: nothing in it ends a URL, so a space or
   // '/' in a password does not hide the rest of it, and nothing in it is taken
   // for an IPv6 address.
   static void RedactEncodedToken(const char *encoded_text, xstring &out);
   static void RedactSettingValue(const char *canonical_name, const char *raw_value, xstring &out);
};

} // namespace lftp_api

#endif // API_POLICY_H
