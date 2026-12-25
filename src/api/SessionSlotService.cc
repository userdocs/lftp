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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "api/SessionSlotService.h"
#include "api/ApiText.h"
#include "ConnectionSlot.h"
#include "LsCache.h"
#include "StringSet.h"
#include "misc.h"
#include "url.h"

namespace lftp_api {

namespace {

// The first work done on a string that a client passes to a session or slot call.
ApiStatus check_length(const char *text, const char *field)
{
   if(text && strlen(text) > SessionSlotService::kMaxTextBytes)
      return api_bad_arg("text is longer than 4096 bytes", field);
   return ApiStatus::Ok();
}

// sftp and fish put the user name on the command line of ssh, and "%r" in an
// ssh_config can carry it into a shell command. So only names that neither reads
// as anything else are taken. user is NULL when there is none.
ApiStatus check_user_name(const char *proto, const char *user)
{
   if(!user || (strcmp(proto, "sftp") != 0 && strcmp(proto, "fish") != 0))
      return ApiStatus::Ok();
   bool ok = *user && *user != '-';
   for(const char *p = user; ok && *p; p++) {
      ok = static_cast<unsigned char>(*p) >= 0x80 || api_is_alpha_char(*p) || api_is_digit_char(*p)
           || strchr("._@+-", *p);
   }
   if(ok)
      return ApiStatus::Ok();
   return api_bad_arg("a user name for sftp or fish may hold only letters, digits, '.', '_', '@', '+', '-' "
                      "and non-ASCII characters, and may not start with '-'", "user");
}

// The port that a URL of this protocol stands for when it names none: the
// *_DEFAULT_PORT of ftpclass.cc and Http.cc (hftp asks its proxy for an ftp://
// URL). NULL for sftp and fish, where the configuration of ssh decides.
const char *default_port(const char *scheme)
{
   static const struct { const char *scheme, *port; } ports[] = {
      {"ftp", "21"}, {"hftp", "21"}, {"ftps", "990"}, {"http", "80"}, {"https", "443"},
   };
   for(size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++) {
      if(!strcmp(scheme, ports[i].scheme))
         return ports[i].port;
   }
   return 0;
}

bool all_digits(const char *s)
{
   if(!*s)
      return false;
   for(; *s; s++) {
      if(!api_is_digit_char(*s))
         return false;
   }
   return true;
}

// Digits only, 1..65535, normalised without leading zeros.
ApiStatus normalize_port(const char *port, xstring_c &out)
{
   size_t len = strlen(port);
   if(len == 0 || len > 5 || !all_digits(port))
      return api_bad_arg("port must be a number from 1 to 65535", "port");
   long v = strtol(port, 0, 10);
   if(v < 1 || v > 65535)
      return api_bad_arg("port must be a number from 1 to 65535", "port");
   xstring tmp;
   tmp.setf("%ld", v);
   out.set(tmp.get());
   return ApiStatus::Ok();
}

// bm:/slot: are expanded by ParsedURL, so they are refused before any parse.
// A scheme-less host that merely starts with "bm:<digits>" is a host:port.
ApiStatus classify_text(const char *text, ApiSchemeProbe &sp, bool &is_file_form, bool &explicit_url)
{
   sp = api_probe_scheme(text);
   if(sp.colon) {
      xstring name;
      api_lower_into(text, sp.len, name);
      if(api_is_pseudo_scheme(name.get()) && (sp.slashes || !api_is_digit_char(sp.after_colon)))
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "protocol is not allowed by policy", "proto");
   }
   if(strstr(text, "://") && !sp.slashes)
      return api_bad_arg("url must start with a scheme", "url_or_host");
   is_file_form = sp.colon && !sp.slashes && sp.len == 4 && !strncasecmp(text, "file", 4);
   explicit_url = sp.slashes || is_file_form;
   return ApiStatus::Ok();
}

// Login() resets the cwd to "~" and drops Path::url. Protocols that keep the
// directory as a URL (http, https) then misbehave: Http appends '/' to the empty
// url on a verified cd and ends up with the url "/". Rebuild it the way
// BuildAccess does, without userinfo.
void ensure_cwd_url(const FileAccess *fa, FileAccess::Path &cwd)
{
   if(!strcmp(fa->GetProto(), "file") || !url::dir_needs_trailing_slash(fa->GetProto()) || api_has(cwd.url.get()))
      return;
   xstring path;
   const char *p = api_has(cwd.path.get()) ? cwd.path.get() : "~";
   if(p[0] != '/')
      path.append('/');
   path.append(p);
   if(!cwd.is_file && path.last_char() != '/')
      path.append('/');
   ParsedURL ru;   // assembled from the object's own fields, nothing is parsed
   ru.proto.set(fa->GetVisualProto());
   ru.host.set(fa->GetHostName());
   if(api_has(fa->GetPort()))
      ru.port.set(fa->GetPort());
   ru.path.set(path.get());
   xstring rebuilt;
   ru.CombineTo(rebuilt);
   cwd.SetURL(rebuilt.get());
}

// Fills the fields shared by sessions, slots and the connection cache, so that
// redaction cannot diverge between them.
void fill_endpoint(const FileAccess *fa, xstring_c &proto, xstring_c &host, xstring_c &port, xstring_c &user,
                   bool &has_password, xstring_c &connect_url, xstring_c &remote_cwd, bool &is_connected)
{
   proto.set(api_nz(fa->GetVisualProto()));
   host.set(api_nz(fa->GetHostName()));
   port.set(api_nz(fa->GetPort()));
   user.set(api_nz(fa->GetUser()));
   const char *pw = fa->GetPassword();
   has_password = pw && *pw;

   xstring raw;
   raw.set(fa->GetConnectURL(has_password ? FileAccess::WITH_PASSWORD : FileAccess::NO_PASSWORD).get());
   xstring red;
   ApiPolicy::RedactUrl(raw.get(), red);
   connect_url.set(red.get());

   // The cwd is masked the way connect_url is: in its encoded form, where a space
   // inside a nested URL's password no longer ends the URL early. The encoding
   // is lossless, so ordinary paths come out unchanged.
   xstring cwd_enc;
   cwd_enc.set(url::encode(api_nz(fa->GetCwd().path.get()), URL_PATH_UNSAFE).get());
   xstring cwd_red;
   ApiPolicy::RedactUrl(cwd_enc.get(), cwd_red);
   remote_cwd.set(url::decode(api_nz(cwd_red.get())));

   is_connected = fa->IsConnected() != 0;
}

bool is_local_access(const FileAccess *fa)
{
   return !strcmp(fa->GetProto(), "file");
}

// Cached listings and HTTP challenges hold a copy of the session's login. They
// must not outlive the session that made them (see the credential rules in the
// Milestone 3 design, D4): drop them when the session ends or its login changes.
void forget_cached_credentials(FileAccess *fa)
{
   if(is_local_access(fa))
      return;
   FileAccess::cache->ForgetSite(fa);
   fa->ForgetCredentials();
}

// Slot names are framed by whitespace in KeyValueDB: [A-Za-z0-9._-]{1,64}.
ApiStatus check_slot_name(const char *name)
{
   if(!name || !*name)
      return api_bad_arg("slot name is required", "slot_name");
   size_t len = strlen(name);
   if(len > 64)
      return api_bad_arg("slot name is longer than 64 characters", "slot_name");
   for(size_t i = 0; i < len; i++) {
      char c = name[i];
      if(!(api_is_alpha_char(c) || api_is_digit_char(c) || c == '.' || c == '_' || c == '-'))
         return api_bad_arg("slot name may only contain letters, digits, '.', '_' and '-'", "slot_name");
   }
   return ApiStatus::Ok();
}

bool slot_exists(const char *name)
{
   StringSet names;
   ConnectionSlot::ListNames(names);
   for(int i = 0; i < names.Count(); i++) {
      if(!strcmp(names[i], name))
         return true;
   }
   return false;
}

// What a slot holds, password included: used only to notice that somebody else
// changed it, never returned.
void slot_snapshot_of(const FileAccess *fa, xstring_c &out)
{
   xstring raw;
   raw.set(fa->GetConnectURL(FileAccess::WITH_PASSWORD).get());
   out.set(raw.get());
}

// Puts the location of fa into slot "name" (a clone: the slot never shares the object).
// Nothing goes to SessionPool: a replaced or dropped slot object carries a
// password, and the pool hands objects out again (and evicts live ones when full).
ApiStatus store_slot(const char *name, const FileAccess *fa, xstring_c *snapshot_out)
{
   const FileAccess *stored = ConnectionSlot::FindSession(name);
   // A slot the CLI created from an unusable URL has no session.
   if(!stored && slot_exists(name))
      ConnectionSlot::Delete(name);
   if(stored && stored->SameSiteAs(fa) && !strcmp(api_nz(stored->GetVisualProto()), api_nz(fa->GetVisualProto())))
      ConnectionSlot::SetCwd(name, fa->GetCwd());   // same login: only the directory moved, no clone
   else
      ConnectionSlot::Replace(name, fa);
   stored = ConnectionSlot::FindSession(name);
   if(!stored)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "slot could not be stored", "slot_name");
   if(snapshot_out)
      slot_snapshot_of(stored, *snapshot_out);
   return ApiStatus::Ok();
}

} // namespace

ApiSessionOpenParams::ApiSessionOpenParams()
   : has_password(false),
     anonymous(false),
     no_bookmark(false),
     verify(false)
{
}

ApiSessionInfo::ApiSessionInfo()
   : has_password(false),
     is_connected(false),
     state(LFTP_API_SESSION_READY),
     last_error_code(LFTP_API_OK)
{
}

ApiSlotEntry::ApiSlotEntry()
   : has_password(false),
     is_connected(false)
{
}

ApiCachedSessionEntry::ApiCachedSessionEntry()
   : pool_index(-1),
     has_password(false),
     is_connected(false)
{
}

SessionSlotService::SessionEntry::SessionEntry()
   : verifying_cd(false),
     verifying_login(false),
     state(LFTP_API_SESSION_READY),
     last_error_code(LFTP_API_OK)
{
}

struct SessionSlotService::OpenTarget {
   xstring_c scheme;      // lower case
   xstring_c host;        // decoded, without brackets
   xstring_c port;        // normalised, empty when unset
   xstring_c user;
   xstring_c pass;
   xstring_c path;        // decoded URL path (remote protocols), empty when unset
   xstring_c local_dir;   // file: confined canonical directory
   bool has_pass;
   bool anonymous;
   bool is_file;
   OpenTarget() : has_pass(false), anonymous(false), is_file(false) {}
};

SessionSlotService::SessionSlotService(const ApiPolicy &pol, const BookmarkAliasCacheService &bm_service)
   : policy(pol),
     bookmarks(bm_service),
     next_id(0),
     identity_listener(0)
{
}

SessionSlotService::~SessionSlotService()
{
   for(int i = 0; i < sessions.count(); i++) {
      FileAccess *fa = sessions[i]->fa.get_non_const();
      if(fa) {
         forget_cached_credentials(fa);
         fa->Close();
         fa->Disconnect();
      }
   }
}

SessionSlotService::SessionEntry *SessionSlotService::FindEntry(const char *session_id, int *index_out,
                                                                ApiStatus *error_out) const
{
   ApiStatus length = check_length(session_id, "session_id");
   if(!length.ok()) {
      *error_out = length;
      return 0;
   }
   if(!session_id || !*session_id) {
      *error_out = api_bad_arg("session id is required", "session_id");
      return 0;
   }
   for(int i = 0; i < sessions.count(); i++) {
      if(!strcmp(sessions[i]->id.get(), session_id)) {
         if(index_out)
            *index_out = i;
         return sessions[i].get_non_const();
      }
   }
   *error_out = ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "session not found", "session_id");
   return 0;
}

void SessionSlotService::FillInfo(const SessionEntry *e, ApiSessionInfo *out) const
{
   if(!out)
      return;
   out->session_id.set(e->id.get());
   fill_endpoint(e->fa.get(), out->proto, out->host, out->port, out->user, out->has_password,
                 out->connect_url, out->remote_cwd, out->is_connected);
   out->local_cwd.set(api_nz(e->local_cwd.get()));
   out->slot_name.set(IsBindingIntact(e) ? e->slot_name.get() : "");
   out->state = e->state;
   out->last_error_code = e->last_error_code;
   out->last_error.set(api_nz(e->last_error.get()));
}

// Initial local_cwd: the process cwd only when policy allows it, otherwise the
// first allowed directory, otherwise empty (every lcd is then refused).
void SessionSlotService::InitialLocalCwd(xstring_c &out) const
{
   xstring_c cwd;
   xgetcwd_to(cwd);
   xstring_c canon;
   if(cwd.get() && policy.ValidateLocalPath(cwd.get(), &canon).ok() && canon.get()) {
      out.set(canon.get());
      return;
   }
   out.set(api_nz(policy.FirstAllowedLocalDir()));
}

ApiStatus SessionSlotService::ConfineLocalDir(const char *path, const char *base_dir,
                                              xstring_c *canonical_out) const
{
   if(!path || !*path)
      return api_bad_arg("local path is empty", "local_path");
   if(!api_text_is_safe(path, true))
      return api_unsafe_text("local_path");
   if(policy.AllowedLocalDirCount() == 0)
      return ApiPolicy::NoLocalDirError("local_path");

   xstring candidate;
   ApiStatus joined = api_join_local(base_dir, path, "local_path", candidate);
   if(!joined.ok())
      return joined;

   xstring_c canonical;
   ApiStatus st = policy.ValidateLocalPath(candidate.get(), &canonical);
   if(!st.ok())
      return st;

   struct stat sb;
   if(stat(canonical.get(), &sb) != 0) {
      int err = errno;
      if(err == ENOENT)
         return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "local directory does not exist", "local_path", err);
      if(err == EACCES)
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "local directory is not accessible", "local_path", err);
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local directory cannot be inspected", "local_path", err);
   }
   if(!S_ISDIR(sb.st_mode))
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local path is not a directory", "local_path", ENOTDIR);
   if(canonical_out)
      canonical_out->set(canonical.get());
   return ApiStatus::Ok();
}

// Every check happens here, before FileAccess::New and before any ParsedURL is
// constructed for a scheme that has not been vetted.
ApiStatus SessionSlotService::ResolveTarget(const ApiSessionOpenParams &p, const char *initial_local_cwd,
                                            OpenTarget &t) const
{
   // 0. the length of every text input
   const struct { const char *text, *field; } inputs[] = {
      {p.url_or_host.get(), "url_or_host"}, {p.proto.get(), "proto"},       {p.port.get(), "port"},
      {p.user.get(), "user"},               {p.password.get(), "password"}, {p.slot_name.get(), "slot_name"},
   };
   for(size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
      ApiStatus length = check_length(inputs[i].text, inputs[i].field);
      if(!length.ok())
         return length;
   }

   // 1. control characters, raw and percent-encoded, in every text input
   if(!api_text_is_safe(p.url_or_host.get(), true))
      return api_unsafe_text("url_or_host");
   if(!api_text_is_safe(p.proto.get(), true))
      return api_unsafe_text("proto");
   if(!api_text_is_safe(p.port.get(), true))
      return api_unsafe_text("port");
   // user, password and slot name are literal text and never URL-decoded, so only raw
   // control characters matter: "%0a" inside a password must reach the server unchanged.
   // Parts decoded from a URL are re-checked after parsing.
   if(!api_text_is_safe(p.user.get(), false))
      return api_unsafe_text("user");
   if(!api_text_is_safe(p.password.get(), false))
      return api_unsafe_text("password");
   if(!api_text_is_safe(p.slot_name.get(), false))
      return api_unsafe_text("slot_name");

   ApiStatus st;
   if(api_has(p.slot_name)) {
      st = check_slot_name(p.slot_name.get());
      if(!st.ok())
         return st;
   }
   xstring param_proto;
   if(api_has(p.proto)) {
      st = policy.CheckProtocol(p.proto.get());
      if(!st.ok())
         return st;
      api_lower_into(p.proto.get(), strlen(p.proto.get()), param_proto);
   }

   // 2. bookmark lookup for scheme-less text that is a legal bookmark name
   const char *text = api_nz(p.url_or_host.get());
   ApiSchemeProbe sp;
   bool is_file_form = false;
   bool explicit_url = false;
   st = classify_text(text, sp, is_file_form, explicit_url);
   if(!st.ok())
      return st;

   xstring_c bookmark_url;
   if(!explicit_url && !p.no_bookmark && !api_has(p.proto) && *text) {
      st = bookmarks.LookupValidatedBookmarkRawUrl(text, &bookmark_url);
      if(st.ok()) {
         text = api_nz(bookmark_url.get());
         if(!api_text_is_safe(text, true))
            return api_unsafe_text("url_or_host");
         st = classify_text(text, sp, is_file_form, explicit_url);
         if(!st.ok())
            return st;
         if(!explicit_url)
            return api_bad_arg("stored bookmark is not a usable url", "url_or_host");
      } else if(st.code == LFTP_API_ERR_NOT_FOUND
             || (st.code == LFTP_API_ERR_INVALID_ARGUMENT && !strcmp(api_nz(st.field.get()), "name"))) {
         // not a bookmark: the text is a host name
      } else {
         return st;   // a stored but rejected bookmark is never dialled as a host
      }
   }

   // 3./4. scheme: textual extraction, policy check, then lower case everywhere
   xstring scheme;
   xstring norm;
   if(explicit_url) {
      size_t slen = is_file_form ? 4 : sp.len;
      api_lower_into(text, slen, scheme);
      st = policy.CheckProtocol(scheme.get());
      if(!st.ok())
         return st;
      if(api_is_pseudo_scheme(scheme.get()))
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "protocol is not allowed by policy", "proto");
      if(param_proto.length() > 0 && strcmp(param_proto.get(), scheme.get()) != 0)
         return api_bad_arg("proto does not match the url scheme", "proto");
      norm.set(scheme.get());
      norm.append(text + slen);
   } else {
      scheme.set(param_proto.length() > 0 ? param_proto.get() : "ftp");   // cmd:default-protocol is not consulted
      st = policy.CheckProtocol(scheme.get());
      if(!st.ok())
         return st;
      if(api_is_pseudo_scheme(scheme.get()))
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "protocol is not allowed by policy", "proto");
      if(!*text && strcmp(scheme.get(), "file") != 0)
         return api_bad_arg("host is required", "url_or_host");
      norm.set(scheme.get());
      norm.append("://");
      norm.append(text);
   }

   // 5. parse; everything below works on decoded values
   ParsedURL u;
   u.parse(norm.get(), true);
   if(!u.proto || strcmp(u.proto.get(), scheme.get()) != 0)
      return api_bad_arg("url is not understood", "url_or_host");
   if(!api_text_is_safe(u.user.get(), false) || !api_text_is_safe(u.pass.get(), false)
   || !api_text_is_safe(u.host.get(), false) || !api_text_is_safe(u.path.get(), false)
   || u.path.length() != strlen(api_nz(u.path.get())))
      return api_unsafe_text("url_or_host");

   t.scheme.set(scheme.get());

   if(!strcmp(scheme.get(), "file")) {
      t.is_file = true;
      if(api_has(p.user) || p.has_password || api_has(p.port) || p.anonymous
      || api_has(u.user) || u.pass.get() || api_has(u.port))
         return api_bad_arg("file sessions take no user, password or port", "url_or_host");
      const char *h = u.host.get();
      if(h && *h && strcasecmp(h, "localhost") != 0)
         return api_bad_arg("file sessions cannot name a remote host", "url_or_host");
      const char *path = u.path.get();
      if(!path || !*path) {
         if(!initial_local_cwd || !*initial_local_cwd)
            return ApiPolicy::NoLocalDirError("url_or_host");
         return ConfineLocalDir(initial_local_cwd, 0, &t.local_dir);
      }
      if(path[0] == '/' || (path[0] == '~' && (path[1] == 0 || path[1] == '/')))
         return ConfineLocalDir(path, 0, &t.local_dir);
      return api_bad_arg("file path must be absolute or start with ~", "url_or_host");
   }

   // remote protocols: host, port, credentials
   st = ApiPolicy::CheckHost(u.host.get());
   if(!st.ok())
      return st;
   t.host.set(u.host.get());

   const char *port_text = api_has(p.port) ? p.port.get() : (api_has(u.port) ? u.port.get() : 0);
   if(port_text) {
      st = normalize_port(port_text, t.port);
      if(!st.ok())
         return st;
   }

   const char *url_user = api_has(u.user) ? u.user.get() : 0;
   const char *user = api_has(p.user) ? p.user.get() : url_user;
   bool has_pass = false;
   bool saved_pass = false;   // the password is the one a bookmark holds
   const char *pass = 0;
   if(p.has_password) {
      has_pass = true;
      pass = api_nz(p.password.get());
   } else if(u.pass.get() && (!api_has(p.user) || (url_user && !strcmp(p.user.get(), url_user)))) {
      has_pass = true;
      pass = u.pass.get();
      saved_pass = (bookmark_url.get() != 0);
   }

   if(p.anonymous) {
      if(user || has_pass)
         return api_bad_arg("anonymous login cannot carry a user or password", "anonymous");
      t.anonymous = true;
   } else {
      if(user && !has_pass)
         return api_bad_arg("a user name requires a password; pass an empty password for a blank one", "password");
      if(!user && has_pass)
         return api_bad_arg("a password requires a user name", "user");
   }
   st = check_user_name(scheme.get(), user);
   if(!st.ok())
      return st;
   // A saved login stays with the port it was saved for. The error names neither
   // that port nor the password.
   if(saved_pass && api_has(p.port)) {
      const char *own = api_has(u.port) ? u.port.get() : default_port(scheme.get());
      xstring_c own_port;
      if(!own || !normalize_port(own, own_port).ok() || strcmp(own_port.get(), t.port.get()) != 0)
         return api_bad_arg("a bookmark's login can only be used with its own port", "port");
   }

   if(user)
      t.user.set(user);
   if(has_pass) {
      t.pass.set(pass);
      t.has_pass = true;
   }
   if(api_has(u.path))
      t.path.set(u.path.get());
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::BuildAccess(const OpenTarget &t, FileAccess **out_fa) const
{
   FileAccess *fa;
   if(t.is_file)
      fa = FileAccess::New(t.scheme.get(), 0, 0);
   else
      fa = FileAccess::New(t.scheme.get(), t.host.get(), api_has(t.port) ? t.port.get() : 0);
   if(!fa)
      return api_bad_arg("protocol is not supported", "proto");

   // FileAccess::New may substitute another protocol (ftp -> hftp behind an http
   // proxy); the allowlist covers the class that will really run.
   ApiStatus pst = policy.CheckProtocol(api_nz(fa->GetProto()));
   if(!pst.ok()) {
      SMTaskRef<FileAccess> unused;
      unused = fa;
      return pst;
   }

   if(t.is_file) {
      // never leave LocalAccess with its default xgetcwd()
      fa->SetCwd(FileAccess::Path(t.local_dir.get()));
   } else {
      // explicit Login with a non-NULL password: no ~/.netrc, no other session's password
      if(api_has(t.user))
         fa->Login(t.user.get(), t.has_pass ? t.pass.get() : "");
      if(api_has(t.path)) {
         bool is_file = false;
         xstring rebuilt;
         if(url::dir_needs_trailing_slash(t.scheme.get()) || url::dir_needs_trailing_slash(fa->GetProto())) {
            is_file = t.path.last_char() != '/';
            ParsedURL ru;
            ru.proto.set(t.scheme.get());
            ru.host.set(t.host.get());
            if(api_has(t.port))
               ru.port.set(t.port.get());
            ru.path.set(t.path.get());
            ru.CombineTo(rebuilt);   // without userinfo
         }
         fa->SetCwd(FileAccess::Path(t.path.get(), is_file, rebuilt.length() > 0 ? rebuilt.get() : 0));
      }
   }
   *out_fa = fa;
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::CheckSessionLimit() const
{
   if(sessions.count() >= kMaxSessions)
      return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "too many sessions: close one first");
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::OpenSession(const ApiSessionOpenParams &params, ApiSessionInfo *out)
{
   ApiStatus room = CheckSessionLimit();
   if(!room.ok())
      return room;
   xstring_c initial;
   InitialLocalCwd(initial);

   OpenTarget target;
   ApiStatus st = ResolveTarget(params, initial.get(), target);
   if(!st.ok())
      return st;

   FileAccess *fa = 0;
   st = BuildAccess(target, &fa);
   if(!st.ok())
      return st;
   if(!fa)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "session object was not created");

   SessionEntry *e = new SessionEntry;
   xstring id;
   id.setf("s%lu", ++next_id);
   e->id.set(id.get());
   e->fa = fa;
   e->local_cwd.set(api_nz(initial.get()));
   sessions.append(e);
   if(api_has(params.slot_name)) {
      if(params.verify && !target.is_file) {
         e->pending_slot.set(params.slot_name.get());   // bound after the server agreed
      } else {
         st = BindAndWrite(e, params.slot_name.get());
         if(!st.ok()) {
            e->fa.get_non_const()->Disconnect();
            sessions.remove(sessions.count() - 1);
            return st;
         }
      }
   }
   // file: needs no connection; its stat() check already was the verification
   if(params.verify && !target.is_file)
      BeginVerification(e, FileAccess::Path(fa->GetCwd()), false, false);
   FillInfo(e, out);
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::GetSession(const char *session_id, ApiSessionInfo *out)
{
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   FillInfo(e, out);
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::ListSessions(xarray_p<ApiSessionInfo> &out)
{
   out.truncate();
   for(int i = 0; i < sessions.count(); i++) {
      ApiSessionInfo *info = new ApiSessionInfo;
      FillInfo(sessions[i].get(), info);
      out.append(info);
   }
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::SetLocalDir(const char *session_id, const char *local_path, ApiSessionInfo *out)
{
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   ApiStatus length = check_length(local_path, "local_path");
   if(!length.ok())
      return length;
   xstring_c canonical;
   ApiStatus st = ConfineLocalDir(local_path, e->local_cwd.get(), &canonical);
   if(!st.ok())
      return st;
   e->local_cwd.set(canonical.get());   // never chdir(): the process cwd is global
   FillInfo(e, out);
   return ApiStatus::Ok();
}

// A session is busy while its verification runs, or while a borrower left an
// operation open on the FileAccess it was handed. Touching it would abort that work.
ApiStatus SessionSlotService::CheckIdle(const SessionEntry *e) const
{
   if(e->state == LFTP_API_SESSION_VERIFYING)
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "session is being verified", "session_id");
   if(e->fa.get_non_const()->IsOpen())
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "session has an operation in progress", "session_id");
   return ApiStatus::Ok();
}

// The one place where a cwd or login change becomes final, whether it was
// verified or not: the session is READY and every trace of a pending change is gone.
void SessionSlotService::FinishChange(SessionEntry *e)
{
   e->state = LFTP_API_SESSION_READY;
   e->last_error_code = LFTP_API_OK;
   e->last_error.set("");
   e->verifying_cd = false;
   e->verifying_login = false;
   e->prev_user.set(0);   // do not keep a second copy of the old password around
   e->prev_pass.set(0);
   if(api_has(e->pending_slot)) {
      xstring_c name;
      name.set(e->pending_slot.get());
      e->pending_slot.set(0);
      (void)BindAndWrite(e, name.get());   // a failure leaves the session unbound
   } else {
      PushToSlot(e);
   }
}

void SessionSlotService::BeginVerification(SessionEntry *e, const FileAccess::Path &target, bool is_cd, bool is_login)
{
   FileAccess *fa = e->fa.get_non_const();
   FileAccess::Path wanted(target);   // PathVerify closes the object, so work on a copy
   e->verifying_cd = is_cd;
   e->verifying_login = is_login;
   e->state = LFTP_API_SESSION_VERIFYING;
   e->last_error_code = LFTP_API_OK;
   e->last_error.set("");
   fa->DontSleep();   // an explicit API request is not subject to the reconnect delay
   fa->PathVerify(wanted);
}

void SessionSlotService::FailVerification(SessionEntry *e, int res)
{
   FileAccess *fa = e->fa.get_non_const();
   // the message must be read before Close(), which clears it; it can echo the password
   xstring_c text;
   api_redact_error_text(fa->StrError(res), fa->GetPassword(), text);
   lftp_api_err_t code = api_map_access_error(res);

   fa->Close();
   if(e->verifying_login) {
      // back to the credentials that worked, and the directory the session was in;
      // nothing fetched with the refused ones stays behind
      forget_cached_credentials(fa);
      fa->Disconnect();
      fa->Login(e->prev_user.get(), e->prev_user.get() ? api_nz(e->prev_pass.get()) : 0);
      fa->SetCwd(e->prev_cwd);
      fa->DontSleep();
   } else if(e->verifying_cd) {
      fa->SetCwd(e->prev_cwd);
   }
   e->pending_slot.set(0);   // a session that failed its opening verification is never bound
   e->state = LFTP_API_SESSION_ERROR;
   e->last_error_code = code;
   e->last_error.set(text.get());
   e->verifying_cd = false;
   e->verifying_login = false;
   e->prev_user.set(0);
   e->prev_pass.set(0);
}

void SessionSlotService::TickEntry(SessionEntry *e)
{
   FileAccess *fa = e->fa.get_non_const();
   int res = fa->Done();
   if(res == FileAccess::IN_PROGRESS)
      return;
   if(res == FileAccess::OK) {
      // every protocol has set its own cwd by now (no ChdirAccept() needed)
      fa->Close();
      FinishChange(e);
      return;
   }
   FailVerification(e, res);
}

void SessionSlotService::TickVerifications()
{
   for(int i = 0; i < sessions.count(); i++) {
      SessionEntry *e = sessions[i].get_non_const();
      if(e->state == LFTP_API_SESSION_VERIFYING)
         TickEntry(e);
   }
}

ApiStatus SessionSlotService::StartLogin(SessionEntry *e, const char *user, const char *pass, bool verify)
{
   if(identity_listener)
      identity_listener->BeforeIdentityChange(e->id);   // the old password is still there
   FileAccess *fa = e->fa.get_non_const();
   e->prev_user.set(fa->GetUser());
   e->prev_pass.set(fa->GetPassword());
   e->prev_cwd = fa->GetCwd();

   // Login() keeps a live connection that belongs to the old credentials, and the
   // caches keep what was fetched with them
   forget_cached_credentials(fa);
   fa->Close();
   fa->Disconnect();
   fa->Login(user, pass);   // pass is NULL only for the anonymous login
   {
      FileAccess::Path home(fa->GetCwd());
      ensure_cwd_url(fa, home);
      fa->SetCwd(home);
   }
   if(!verify) {
      FinishChange(e);
      return ApiStatus::Ok();
   }
   BeginVerification(e, fa->GetCwd(), false, true);
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::LoginSession(const char *session_id, const char *user, const char *password,
                                           bool verify, ApiSessionInfo *out)
{
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   ApiStatus length = check_length(user, "user");
   if(length.ok())
      length = check_length(password, "password");
   if(!length.ok())
      return length;
   if(!api_has(user))
      return api_bad_arg("user name is required; use the anonymous login for none", "user");
   if(!password)
      return api_bad_arg("a user name requires a password; pass an empty password for a blank one", "password");
   if(!api_text_is_safe(user, false))
      return api_unsafe_text("user");
   if(!api_text_is_safe(password, false))
      return api_unsafe_text("password");

   FileAccess *fa = e->fa.get_non_const();
   // Login() and Connect() reset the cwd to "~", which would leave the confined directory
   if(is_local_access(fa))
      return api_bad_arg("file sessions have no login", "session_id");
   ApiStatus name = check_user_name(fa->GetProto(), user);
   if(!name.ok())
      return name;
   ApiStatus busy = CheckIdle(e);
   if(!busy.ok())
      return busy;

   ApiStatus st = StartLogin(e, user, password, verify);
   if(!st.ok())
      return st;
   FillInfo(e, out);
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::AnonymousLoginSession(const char *session_id, bool verify, ApiSessionInfo *out)
{
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   if(is_local_access(e->fa.get()))
      return api_bad_arg("file sessions have no login", "session_id");
   ApiStatus busy = CheckIdle(e);
   if(!busy.ok())
      return busy;

   ApiStatus st = StartLogin(e, 0, 0, verify);
   if(!st.ok())
      return st;
   FillInfo(e, out);
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::ChangeRemoteDir(const char *session_id, const char *remote_path, bool verify,
                                              ApiSessionInfo *out)
{
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   ApiStatus length = check_length(remote_path, "remote_path");
   if(!length.ok())
      return length;
   if(!api_has(remote_path))
      return api_bad_arg("remote path is empty", "remote_path");
   if(!api_text_is_safe(remote_path, true))
      return api_unsafe_text("remote_path");
   if(api_looks_like_url(remote_path))
      return api_bad_arg("remote path must be a directory name, not a URL", "remote_path");

   FileAccess *fa = e->fa.get_non_const();
   ApiStatus busy = CheckIdle(e);
   if(!busy.ok())
      return busy;

   if(is_local_access(fa)) {
      // the stat() check inside ConfineLocalDir is the verification; LocalAccess would chdir()
      xstring_c canonical;
      ApiStatus st = ConfineLocalDir(remote_path, fa->GetCwd().path.get(), &canonical);
      if(!st.ok())
         return st;
      fa->SetCwd(FileAccess::Path(canonical.get()));
      FinishChange(e);
      FillInfo(e, out);
      return ApiStatus::Ok();
   }

   // cd names a directory: protocols that need a trailing slash get one, so that
   // successive relative cds compose
   xstring dir;
   dir.set(remote_path);
   if(url::dir_needs_trailing_slash(fa->GetProto()) && dir.last_char() != '/')
      dir.append('/');
   FileAccess::Path wanted(fa->GetCwd());
   ensure_cwd_url(fa, wanted);
   wanted.Change(dir.get(), false);
   ensure_cwd_url(fa, wanted);   // Change() drops the URL for "/~user"

   if(!verify) {
      fa->SetCwd(wanted);
      FinishChange(e);
   } else {
      e->prev_cwd = fa->GetCwd();
      BeginVerification(e, wanted, true, false);
   }
   FillInfo(e, out);
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::DisconnectIdleSession(const char *session_id, bool all_sessions)
{
   ApiStatus length = check_length(session_id, "session_id");   // also where it is not used
   if(!length.ok())
      return length;
   if(all_sessions) {
      for(int i = 0; i < sessions.count(); i++) {
         SessionEntry *e = sessions[i].get_non_const();
         if(CheckIdle(e).ok())   // busy sessions are skipped
            e->fa.get_non_const()->Disconnect();
      }
      return ApiStatus::Ok();
   }
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   ApiStatus busy = CheckIdle(e);
   if(!busy.ok())
      return busy;
   e->fa.get_non_const()->Disconnect();
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::CloseSession(const char *session_id, bool disconnect)
{
   int index = -1;
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, &index, &err);
   if(!e)
      return err;

   FileAccess *fa = e->fa.get_non_const();
   fa->Close();   // aborts any operation still running on the object
   // A session pooled on purpose keeps its password in the pool (Milestone 2), but
   // no listing or challenge fetched with it stays in the global caches.
   forget_cached_credentials(fa);
   // only a session in a settled state is worth keeping: an unfinished or failed
   // verification may have left the object half connected or with unproven credentials
   bool pool_it = !disconnect && e->state == LFTP_API_SESSION_READY
               && strcmp(fa->GetProto(), "file") != 0 && fa->GetHostName();
   if(pool_it) {
      FileAccess *raw = e->fa.borrow();
      sessions.remove(index);
      SessionPool::Reuse(raw);
   } else {
      fa->Disconnect();
      sessions.remove(index);
   }
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::BorrowSessionFileAccess(const char *session_id, FileAccess **out_fa)
{
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   if(!out_fa)
      return api_bad_arg("output pointer is null", "out_fa");
   ApiStatus busy = CheckIdle(e);   // verifying, or an operation a previous borrower left open
   if(!busy.ok())
      return busy;
   *out_fa = e->fa.get_non_const();
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::CloneForOperation(const char *session_id, FileAccess **out_fa)
{
   if(out_fa)
      *out_fa = 0;
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   if(!out_fa)
      return api_bad_arg("output pointer is null", "out_fa");
   if(e->state == LFTP_API_SESSION_VERIFYING)
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "session is being verified", "session_id");

   const FileAccess *fa = e->fa.get();
   ApiStatus st = policy.CheckProtocol(api_nz(fa->GetVisualProto()));
   if(!st.ok())
      return st;
   st = policy.CheckProtocol(api_nz(fa->GetProto()));   // the class that really runs
   if(!st.ok())
      return st;
   // An SFTP server chooses the directory it reports; a control character in it would
   // reach the remote protocol in every path built from it.
   if(!is_local_access(fa)
   && (!api_text_is_safe(fa->GetCwd().path.get(), false) || !api_text_is_safe(fa->GetCwd().url.get(), false)))
      return api_bad_arg("remote working directory contains control characters", "remote_cwd");

   FileAccess *copy = fa->Clone();
   if(!copy)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "session cannot be cloned", "session_id");
   copy->RestrictRedirects();
   *out_fa = copy;
   return ApiStatus::Ok();
}

bool SessionSlotService::HasSession(const char *session_id) const
{
   ApiStatus unused;
   return FindEntry(session_id, 0, &unused) != 0;
}

ApiStatus SessionSlotService::GetSessionLocalCwd(const char *session_id, xstring_c *out_local_cwd) const
{
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   if(!out_local_cwd)
      return api_bad_arg("output pointer is null", "out_local_cwd");
   out_local_cwd->set(api_nz(e->local_cwd.get()));
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::GetRemoteCwdPath(const char *session_id, FileAccess::Path *out) const
{
   if(out)
      out->Set(static_cast<const char *>(0));
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   if(e->state == LFTP_API_SESSION_VERIFYING)
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "session is being verified", "session_id");
   out->Set(e->fa->GetCwd());
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::RedactForSession(const char *session_id, const char *text, xstring_c &out) const
{
   out.set("");
   ApiStatus err;
   const SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   xstring masked;
   if(!api_mask_password(text, e->fa->GetPassword(), masked)) {
      out.set("***");
      return ApiStatus::Ok();
   }
   api_redact_token(masked.get(), out);
   return ApiStatus::Ok();
}

// ---------------------------------------------------------------------------
// Slot binding
// ---------------------------------------------------------------------------

// A binding is intact while the slot still holds exactly what this service wrote.
// A slot deleted or rewritten by someone else (the lftp CLI shares the table)
// is no longer ours: it is neither updated nor re-created.
bool SessionSlotService::IsBindingIntact(const SessionEntry *e) const
{
   if(!api_has(e->slot_name) || !api_has(e->slot_snapshot))
      return false;
   const FileAccess *stored = ConnectionSlot::FindSession(e->slot_name.get());
   if(!stored)
      return false;
   xstring_c now;
   slot_snapshot_of(stored, now);
   return strcmp(now.get(), e->slot_snapshot.get()) == 0;
}

void SessionSlotService::UnbindHolders(const char *slot_name, const SessionEntry *except)
{
   for(int i = 0; i < sessions.count(); i++) {
      SessionEntry *o = sessions[i].get_non_const();
      if(o == except)
         continue;
      if(api_has(o->slot_name) && !strcmp(o->slot_name.get(), slot_name)) {
         o->slot_name.set(0);
         o->slot_snapshot.set(0);
      }
      // an explicit slot operation is newer than a binding still waiting for its verification
      if(api_has(o->pending_slot) && !strcmp(o->pending_slot.get(), slot_name))
         o->pending_slot.set(0);
   }
}

ApiStatus SessionSlotService::WriteSlot(SessionEntry *e)
{
   return store_slot(e->slot_name.get(), e->fa.get(), &e->slot_snapshot);
}

ApiStatus SessionSlotService::BindAndWrite(SessionEntry *e, const char *slot_name)
{
   UnbindHolders(slot_name, e);
   e->pending_slot.set(0);
   e->slot_name.set(slot_name);
   ApiStatus st = WriteSlot(e);
   if(!st.ok()) {
      e->slot_name.set(0);
      e->slot_snapshot.set(0);
   }
   return st;
}

void SessionSlotService::PushToSlot(SessionEntry *e)
{
   if(!api_has(e->slot_name))
      return;
   if(!IsBindingIntact(e)) {
      e->slot_name.set(0);
      e->slot_snapshot.set(0);
      return;
   }
   if(!WriteSlot(e).ok()) {
      e->slot_name.set(0);
      e->slot_snapshot.set(0);
   }
}

// ---------------------------------------------------------------------------
// Objects that come from the process-global slot table and connection cache
// ---------------------------------------------------------------------------

ApiStatus SessionSlotService::CheckForeignAccess(const FileAccess *fa, xstring_c *file_dir) const
{
   ApiStatus st = policy.CheckProtocol(api_nz(fa->GetVisualProto()));
   if(!st.ok())
      return st;
   st = policy.CheckProtocol(api_nz(fa->GetProto()));   // the class that really runs, after any substitution
   if(!st.ok())
      return st;

   if(is_local_access(fa)) {
      const char *cwd = fa->GetCwd().path.get();
      if(!api_has(cwd))
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "no confined local directory is available", "remote_cwd");
      return ConfineLocalDir(cwd, 0, file_dir);   // absolute or "~" only, inside the allowed roots
   }

   const char *host = fa->GetHostName();
   if(!api_has(host))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "no host", "host");
   if(!api_text_is_safe(host, false))
      return api_unsafe_text("host");
   st = ApiPolicy::CheckHost(host);
   if(!st.ok())
      return st;
   const char *user = fa->GetUser();
   if(!api_text_is_safe(user, false))
      return api_unsafe_text("user");
   st = check_user_name(fa->GetProto(), user);
   if(!st.ok())
      return st;
   if(!api_text_is_safe(fa->GetPassword(), false))
      return api_unsafe_text("password");
   if(api_has(fa->GetPort())) {
      xstring_c port;
      st = normalize_port(fa->GetPort(), port);
      if(!st.ok())
         return st;
   }
   if(!api_text_is_safe(fa->GetCwd().path.get(), false) || !api_text_is_safe(fa->GetCwd().url.get(), false))
      return api_unsafe_text("remote_cwd");
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::AdoptAccess(FileAccess *fa, const char *file_dir, ApiSessionInfo *out)
{
   fa->Close();
   if(api_has(file_dir))
      fa->SetCwd(FileAccess::Path(file_dir));   // the validated, canonical directory
   xstring_c initial;
   InitialLocalCwd(initial);

   SessionEntry *e = new SessionEntry;
   xstring id;
   id.setf("s%lu", ++next_id);
   e->id.set(id.get());
   e->fa = fa;
   e->local_cwd.set(api_nz(initial.get()));
   sessions.append(e);
   FillInfo(e, out);
   return ApiStatus::Ok();
}

// ---------------------------------------------------------------------------
// Named slots
// ---------------------------------------------------------------------------

namespace {

void fill_slot(const char *name, const FileAccess *session, ApiSlotEntry *out)
{
   out->name.set(name);
   if(!session) {
      // a slot the CLI made from an unusable URL: listed by name only
      out->proto.set("");
      out->host.set("");
      out->port.set("");
      out->user.set("");
      out->has_password = false;
      out->connect_url.set("");
      out->remote_cwd.set("");
      out->is_connected = false;
      return;
   }
   fill_endpoint(session, out->proto, out->host, out->port, out->user, out->has_password,
                 out->connect_url, out->remote_cwd, out->is_connected);
}

} // namespace

ApiStatus SessionSlotService::ListSlots(xarray_p<ApiSlotEntry> &out) const
{
   out.truncate();
   StringSet names;
   ConnectionSlot::ListNames(names);
   for(int i = 0; i < names.Count(); i++) {
      ApiSlotEntry *entry = new ApiSlotEntry;
      fill_slot(names[i], ConnectionSlot::FindSession(names[i]), entry);
      out.append(entry);
   }
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::GetSlot(const char *slot_name, ApiSlotEntry *out) const
{
   ApiStatus st = check_slot_name(slot_name);
   if(!st.ok())
      return st;
   const FileAccess *session = ConnectionSlot::FindSession(slot_name);
   if(!session && !slot_exists(slot_name))
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "slot not found", "slot_name");
   if(out)
      fill_slot(slot_name, session, out);
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::AssignSlotFromSession(const char *slot_name, const char *session_id, ApiSlotEntry *out)
{
   ApiStatus st = check_slot_name(slot_name);
   if(!st.ok())
      return st;
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   // a verifying session has no final location yet, and a borrower may be using the object
   st = CheckIdle(e);
   if(!st.ok())
      return st;
   st = BindAndWrite(e, slot_name);
   if(!st.ok())
      return st;
   if(out)
      fill_slot(slot_name, ConnectionSlot::FindSession(slot_name), out);
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::SetSlotUrl(const char *slot_name, const char *url, ApiSlotEntry *out)
{
   ApiStatus st = check_slot_name(slot_name);
   if(!st.ok())
      return st;
   st = check_length(url, "url");
   if(!st.ok())
      return st;
   ApiSessionOpenParams params;
   params.url_or_host.set(api_nz(url));
   OpenTarget target;
   st = ResolveTarget(params, 0, target);   // the same checks as OpenSession, before FileAccess::New
   if(!st.ok())
      return st;
   FileAccess *raw = 0;
   st = BuildAccess(target, &raw);
   if(!st.ok())
      return st;
   SMTaskRef<FileAccess> built;
   built = raw;

   UnbindHolders(slot_name, 0);   // no session describes the new location
   st = store_slot(slot_name, built.get(), 0);
   if(!st.ok())
      return st;
   if(out)
      fill_slot(slot_name, ConnectionSlot::FindSession(slot_name), out);
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::OpenSessionFromSlot(const char *slot_name, ApiSessionInfo *out)
{
   ApiStatus st = check_slot_name(slot_name);
   if(!st.ok())
      return st;
   st = CheckSessionLimit();
   if(!st.ok())
      return st;
   const FileAccess *stored = ConnectionSlot::FindSession(slot_name);
   if(!stored) {
      if(slot_exists(slot_name))
         return api_bad_arg("slot has no usable location", "slot_name");
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "slot not found", "slot_name");
   }
   xstring_c dir;
   st = CheckForeignAccess(stored, &dir);   // before anything is cloned
   if(!st.ok())
      return st;
   FileAccess *copy = stored->Clone();
   if(!copy)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "slot could not be cloned", "slot_name");
   return AdoptAccess(copy, dir.get(), out);
}

ApiStatus SessionSlotService::DeleteSlot(const char *slot_name)
{
   ApiStatus st = check_slot_name(slot_name);
   if(!st.ok())
      return st;
   if(!slot_exists(slot_name))
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "slot not found", "slot_name");
   ConnectionSlot::Delete(slot_name);
   UnbindHolders(slot_name, 0);   // otherwise the next cd would re-create it
   return ApiStatus::Ok();
}

// ---------------------------------------------------------------------------
// Connection cache (scache)
// ---------------------------------------------------------------------------

ApiStatus SessionSlotService::ListCachedSessions(xarray_p<ApiCachedSessionEntry> &out) const
{
   out.truncate();
   for(int i = 0; i < SessionPool::PoolCapacity(); i++) {
      const FileAccess *pooled = SessionPool::PeekSession(i);
      if(!pooled)
         continue;
      ApiCachedSessionEntry *entry = new ApiCachedSessionEntry;
      entry->pool_index = i;
      fill_endpoint(pooled, entry->proto, entry->host, entry->port, entry->user, entry->has_password,
                    entry->connect_url, entry->remote_cwd, entry->is_connected);
      out.append(entry);
   }
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::AdoptCachedSession(int pool_index, ApiSessionInfo *out)
{
   if(pool_index < 0 || pool_index >= SessionPool::PoolCapacity())
      return api_bad_arg("pool index is out of range", "pool_index");
   ApiStatus room = CheckSessionLimit();
   if(!room.ok())
      return room;
   const FileAccess *pooled = SessionPool::PeekSession(pool_index);
   if(!pooled)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no cached session at this index", "pool_index");
   xstring_c dir;
   ApiStatus st = CheckForeignAccess(pooled, &dir);   // Peek first: a refusal leaves the pool untouched
   if(!st.ok())
      return st;
   FileAccess *fa = SessionPool::GetSession(pool_index);
   if(!fa)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no cached session at this index", "pool_index");
   return AdoptAccess(fa, dir.get(), out);
}

ApiStatus SessionSlotService::CloseCachedSession(int pool_index)
{
   if(pool_index < 0 || pool_index >= SessionPool::PoolCapacity())
      return api_bad_arg("pool index is out of range", "pool_index");
   if(!SessionPool::CloseSession(pool_index))
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no cached session at this index", "pool_index");
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::ClearCachedSessions(int *out_closed_count)
{
   int closed = SessionPool::CloseAllNonBlocking();
   if(out_closed_count)
      *out_closed_count = closed;
   return ApiStatus::Ok();
}

} // namespace lftp_api
