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
#include "misc.h"
#include "url.h"

namespace lftp_api {

namespace {

bool is_ctl(char c)
{
   unsigned char uc = static_cast<unsigned char>(c);
   return uc < 0x20 || uc == 0x7f;
}

bool is_alpha_char(char c)
{
   return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool is_digit_char(char c)
{
   return c >= '0' && c <= '9';
}

bool is_scheme_body(char c)
{
   return is_alpha_char(c) || is_digit_char(c) || c == '+' || c == '-' || c == '.';
}

bool is_hex_digit(char c)
{
   return is_digit_char(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int hex_value(char c)
{
   if(is_digit_char(c))
      return c - '0';
   if(c >= 'a' && c <= 'f')
      return c - 'a' + 10;
   return c - 'A' + 10;
}

// Non-NULL, non-empty.
bool has(const char *s)
{
   return s && *s;
}

const char *nz(const char *s)
{
   return s ? s : "";
}

// No control characters; with check_percent also no percent-encoded ones
// (%00, %0d%0a, ...): CR/LF would inject FTP/HTTP commands.
bool text_is_safe(const char *s, bool check_percent)
{
   if(!s)
      return true;
   for(const char *p = s; *p; p++) {
      if(is_ctl(*p))
         return false;
      if(check_percent && p[0] == '%' && is_hex_digit(p[1]) && is_hex_digit(p[2])) {
         int v = hex_value(p[1]) * 16 + hex_value(p[2]);
         if(v < 0x20 || v == 0x7f)
            return false;
      }
   }
   return true;
}

ApiStatus bad_arg(const char *msg, const char *field)
{
   return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, msg, field);
}

ApiStatus unsafe_text(const char *field)
{
   return bad_arg("text contains control characters", field);
}

struct SchemeProbe {
   size_t len;      // length of the leading "scheme" characters, 0 if none
   bool colon;      // followed by ':'
   bool slashes;    // followed by "://"
   char after_colon;// character after the ':' (0 when there is no colon)
};

SchemeProbe probe_scheme(const char *text)
{
   SchemeProbe r = { 0, false, false, 0 };
   if(!is_alpha_char(text[0]))
      return r;
   size_t n = 1;
   while(is_scheme_body(text[n]))
      n++;
   r.len = n;
   r.colon = text[n] == ':';
   r.after_colon = r.colon ? text[n + 1] : '\0';
   r.slashes = r.colon && text[n + 1] == '/' && text[n + 2] == '/';
   return r;
}

void lower_into(const char *s, size_t n, xstring &out)
{
   out.set("");
   for(size_t i = 0; i < n; i++) {
      char c = s[i];
      out.append((c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c);
   }
}

bool is_pseudo_scheme(const char *lower_scheme)
{
   return !strcmp(lower_scheme, "bm") || !strcmp(lower_scheme, "slot");
}

bool all_digits(const char *s)
{
   if(!*s)
      return false;
   for(; *s; s++) {
      if(!is_digit_char(*s))
         return false;
   }
   return true;
}

// Digits only, 1..65535, normalised without leading zeros.
ApiStatus normalize_port(const char *port, xstring_c &out)
{
   size_t len = strlen(port);
   if(len == 0 || len > 5 || !all_digits(port))
      return bad_arg("port must be a number from 1 to 65535", "port");
   long v = strtol(port, 0, 10);
   if(v < 1 || v > 65535)
      return bad_arg("port must be a number from 1 to 65535", "port");
   xstring tmp;
   tmp.setf("%ld", v);
   out.set(tmp.get());
   return ApiStatus::Ok();
}

// bm:/slot: are expanded by ParsedURL, so they are refused before any parse.
// A scheme-less host that merely starts with "bm:<digits>" is a host:port.
ApiStatus classify_text(const char *text, SchemeProbe &sp, bool &is_file_form, bool &explicit_url)
{
   sp = probe_scheme(text);
   if(sp.colon) {
      xstring name;
      lower_into(text, sp.len, name);
      if(is_pseudo_scheme(name.get()) && (sp.slashes || !is_digit_char(sp.after_colon)))
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "protocol is not allowed by policy", "proto");
   }
   if(strstr(text, "://") && !sp.slashes)
      return bad_arg("url must start with a scheme", "url_or_host");
   is_file_form = sp.colon && !sp.slashes && sp.len == 4 && !strncasecmp(text, "file", 4);
   explicit_url = sp.slashes || is_file_form;
   return ApiStatus::Ok();
}

// Fills the fields shared by sessions, slots and the connection cache, so that
// redaction cannot diverge between them.
void fill_endpoint(const FileAccess *fa, xstring_c &proto, xstring_c &host, xstring_c &port, xstring_c &user,
                   bool &has_password, xstring_c &connect_url, xstring_c &remote_cwd, bool &is_connected)
{
   proto.set(nz(fa->GetVisualProto()));
   host.set(nz(fa->GetHostName()));
   port.set(nz(fa->GetPort()));
   user.set(nz(fa->GetUser()));
   const char *pw = fa->GetPassword();
   has_password = pw && *pw;

   xstring raw;
   raw.set(fa->GetConnectURL(has_password ? FileAccess::WITH_PASSWORD : FileAccess::NO_PASSWORD).get());
   xstring red;
   ApiPolicy::RedactUrl(raw.get(), red);
   connect_url.set(red.get());

   xstring cwd_red;
   ApiPolicy::RedactEmbeddedUrls(nz(fa->GetCwd().path.get()), cwd_red);
   remote_cwd.set(cwd_red.get());

   is_connected = fa->IsConnected() != 0;
}

// Server and library messages may echo the password, either inside a URL or as
// plain text: mask both before anything is stored or returned.
void redact_error_text(const char *raw, const char *password, xstring_c &out)
{
   xstring red;
   ApiPolicy::RedactEmbeddedUrls(nz(raw), red);
   xstring masked;
   const char *s = nz(red.get());
   size_t secret_len = has(password) ? strlen(password) : 0;
   while(*s) {
      if(secret_len > 0 && !strncmp(s, password, secret_len)) {
         masked.append("***");
         s += secret_len;
      } else {
         masked.append(*s++);
      }
   }
   out.set(masked.length() > 0 ? masked.get() : "");
}

lftp_api_err_t map_access_error(int res)
{
   return res == FileAccess::NO_FILE ? LFTP_API_ERR_NOT_FOUND : LFTP_API_ERR_REMOTE_PROTOCOL;
}

bool is_local_access(const FileAccess *fa)
{
   return !strcmp(fa->GetProto(), "file");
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
     next_id(0)
{
}

SessionSlotService::~SessionSlotService()
{
   for(int i = 0; i < sessions.count(); i++) {
      FileAccess *fa = sessions[i]->fa.get_non_const();
      if(fa) {
         fa->Close();
         fa->Disconnect();
      }
   }
}

SessionSlotService::SessionEntry *SessionSlotService::FindEntry(const char *session_id, int *index_out,
                                                                ApiStatus *error_out) const
{
   if(!session_id || !*session_id) {
      *error_out = bad_arg("session id is required", "session_id");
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
   out->local_cwd.set(nz(e->local_cwd.get()));
   out->slot_name.set(nz(e->slot_name.get()));
   out->state = e->state;
   out->last_error_code = e->last_error_code;
   out->last_error.set(nz(e->last_error.get()));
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
   out.set(nz(policy.FirstAllowedLocalDir()));
}

ApiStatus SessionSlotService::ConfineLocalDir(const char *path, const char *base_dir,
                                              xstring_c *canonical_out) const
{
   if(!path || !*path)
      return bad_arg("local path is empty", "local_path");
   if(!text_is_safe(path, true))
      return unsafe_text("local_path");

   xstring candidate;
   if(path[0] == '~' && (path[1] == 0 || path[1] == '/')) {
      const char *home = getenv("HOME");
      if(!home || home[0] != '/')
         return bad_arg("HOME is not usable for ~ expansion", "local_path");
      candidate.set(home);
      candidate.append(path + 1);
   } else if(path[0] == '/') {
      candidate.set(path);
   } else {
      if(!base_dir || !*base_dir)
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "no confined local directory is available", "local_path");
      candidate.set(base_dir);
      if(!candidate.ends_with("/"))
         candidate.append('/');
      candidate.append(path);
   }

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
   // 1. control characters, raw and percent-encoded, in every text input
   if(!text_is_safe(p.url_or_host.get(), true))
      return unsafe_text("url_or_host");
   if(!text_is_safe(p.proto.get(), true))
      return unsafe_text("proto");
   if(!text_is_safe(p.port.get(), true))
      return unsafe_text("port");
   // user, password and slot name are literal text and never URL-decoded, so only raw
   // control characters matter: "%0a" inside a password must reach the server unchanged.
   // Parts decoded from a URL are re-checked after parsing.
   if(!text_is_safe(p.user.get(), false))
      return unsafe_text("user");
   if(!text_is_safe(p.password.get(), false))
      return unsafe_text("password");
   if(!text_is_safe(p.slot_name.get(), false))
      return unsafe_text("slot_name");
   if(has(p.slot_name))
      return bad_arg("slot binding is not supported by this call", "slot_name");

   ApiStatus st;
   xstring param_proto;
   if(has(p.proto)) {
      st = policy.CheckProtocol(p.proto.get());
      if(!st.ok())
         return st;
      lower_into(p.proto.get(), strlen(p.proto.get()), param_proto);
   }

   // 2. bookmark lookup for scheme-less text that is a legal bookmark name
   const char *text = nz(p.url_or_host.get());
   SchemeProbe sp;
   bool is_file_form = false;
   bool explicit_url = false;
   st = classify_text(text, sp, is_file_form, explicit_url);
   if(!st.ok())
      return st;

   xstring_c bookmark_url;
   if(!explicit_url && !p.no_bookmark && !has(p.proto) && *text) {
      st = bookmarks.LookupValidatedBookmarkRawUrl(text, &bookmark_url);
      if(st.ok()) {
         text = nz(bookmark_url.get());
         if(!text_is_safe(text, true))
            return unsafe_text("url_or_host");
         st = classify_text(text, sp, is_file_form, explicit_url);
         if(!st.ok())
            return st;
         if(!explicit_url)
            return bad_arg("stored bookmark is not a usable url", "url_or_host");
      } else if(st.code == LFTP_API_ERR_NOT_FOUND
             || (st.code == LFTP_API_ERR_INVALID_ARGUMENT && !strcmp(nz(st.field.get()), "name"))) {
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
      lower_into(text, slen, scheme);
      st = policy.CheckProtocol(scheme.get());
      if(!st.ok())
         return st;
      if(is_pseudo_scheme(scheme.get()))
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "protocol is not allowed by policy", "proto");
      if(param_proto.length() > 0 && strcmp(param_proto.get(), scheme.get()) != 0)
         return bad_arg("proto does not match the url scheme", "proto");
      norm.set(scheme.get());
      norm.append(text + slen);
   } else {
      scheme.set(param_proto.length() > 0 ? param_proto.get() : "ftp");   // cmd:default-protocol is not consulted
      st = policy.CheckProtocol(scheme.get());
      if(!st.ok())
         return st;
      if(is_pseudo_scheme(scheme.get()))
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "protocol is not allowed by policy", "proto");
      if(!*text && strcmp(scheme.get(), "file") != 0)
         return bad_arg("host is required", "url_or_host");
      norm.set(scheme.get());
      norm.append("://");
      norm.append(text);
   }

   // 5. parse; everything below works on decoded values
   ParsedURL u;
   u.parse(norm.get(), true);
   if(!u.proto || strcmp(u.proto.get(), scheme.get()) != 0)
      return bad_arg("url is not understood", "url_or_host");
   if(!text_is_safe(u.user.get(), false) || !text_is_safe(u.pass.get(), false)
   || !text_is_safe(u.host.get(), false) || !text_is_safe(u.path.get(), false)
   || u.path.length() != strlen(nz(u.path.get())))
      return unsafe_text("url_or_host");

   t.scheme.set(scheme.get());

   if(!strcmp(scheme.get(), "file")) {
      t.is_file = true;
      if(has(p.user) || p.has_password || has(p.port) || p.anonymous
      || has(u.user) || u.pass.get() || has(u.port))
         return bad_arg("file sessions take no user, password or port", "url_or_host");
      const char *h = u.host.get();
      if(h && *h && strcasecmp(h, "localhost") != 0)
         return bad_arg("file sessions cannot name a remote host", "url_or_host");
      const char *path = u.path.get();
      if(!path || !*path) {
         if(!initial_local_cwd || !*initial_local_cwd)
            return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "no confined local directory is available", "url_or_host");
         return ConfineLocalDir(initial_local_cwd, 0, &t.local_dir);
      }
      if(path[0] == '/' || (path[0] == '~' && (path[1] == 0 || path[1] == '/')))
         return ConfineLocalDir(path, 0, &t.local_dir);
      return bad_arg("file path must be absolute or start with ~", "url_or_host");
   }

   // remote protocols: host, port, credentials
   st = ApiPolicy::CheckHost(u.host.get());
   if(!st.ok())
      return st;
   t.host.set(u.host.get());

   const char *port_text = has(p.port) ? p.port.get() : (has(u.port) ? u.port.get() : 0);
   if(port_text) {
      st = normalize_port(port_text, t.port);
      if(!st.ok())
         return st;
   }

   const char *url_user = has(u.user) ? u.user.get() : 0;
   const char *user = has(p.user) ? p.user.get() : url_user;
   bool has_pass = false;
   const char *pass = 0;
   if(p.has_password) {
      has_pass = true;
      pass = nz(p.password.get());
   } else if(u.pass.get() && (!has(p.user) || (url_user && !strcmp(p.user.get(), url_user)))) {
      has_pass = true;
      pass = u.pass.get();
   }

   if(p.anonymous) {
      if(user || has_pass)
         return bad_arg("anonymous login cannot carry a user or password", "anonymous");
      t.anonymous = true;
   } else {
      if(user && !has_pass)
         return bad_arg("a user name requires a password; pass an empty password for a blank one", "password");
      if(!user && has_pass)
         return bad_arg("a password requires a user name", "user");
   }
   if(user && user[0] == '-' && (!strcmp(scheme.get(), "sftp") || !strcmp(scheme.get(), "fish")))
      return bad_arg("user name must not start with '-'", "user");

   if(user)
      t.user.set(user);
   if(has_pass) {
      t.pass.set(pass);
      t.has_pass = true;
   }
   if(has(u.path))
      t.path.set(u.path.get());
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::BuildAccess(const OpenTarget &t, FileAccess **out_fa) const
{
   FileAccess *fa;
   if(t.is_file)
      fa = FileAccess::New(t.scheme.get(), 0, 0);
   else
      fa = FileAccess::New(t.scheme.get(), t.host.get(), has(t.port) ? t.port.get() : 0);
   if(!fa)
      return bad_arg("protocol is not supported", "proto");

   if(t.is_file) {
      // never leave LocalAccess with its default xgetcwd()
      fa->SetCwd(FileAccess::Path(t.local_dir.get()));
   } else {
      // explicit Login with a non-NULL password: no ~/.netrc, no other session's password
      if(has(t.user))
         fa->Login(t.user.get(), t.has_pass ? t.pass.get() : "");
      if(has(t.path)) {
         bool is_file = false;
         xstring rebuilt;
         if(url::dir_needs_trailing_slash(t.scheme.get()) || url::dir_needs_trailing_slash(fa->GetProto())) {
            is_file = t.path.last_char() != '/';
            ParsedURL ru;
            ru.proto.set(t.scheme.get());
            ru.host.set(t.host.get());
            if(has(t.port))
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

ApiStatus SessionSlotService::OpenSession(const ApiSessionOpenParams &params, ApiSessionInfo *out)
{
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
   e->local_cwd.set(nz(initial.get()));
   sessions.append(e);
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
   redact_error_text(fa->StrError(res), fa->GetPassword(), text);
   lftp_api_err_t code = map_access_error(res);

   fa->Close();
   if(e->verifying_login) {
      // back to the credentials that worked, and the directory the session was in
      fa->Disconnect();
      fa->Login(e->prev_user.get(), e->prev_user.get() ? nz(e->prev_pass.get()) : 0);
      fa->SetCwd(e->prev_cwd);
      fa->DontSleep();
   } else if(e->verifying_cd) {
      fa->SetCwd(e->prev_cwd);
   }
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
   FileAccess *fa = e->fa.get_non_const();
   e->prev_user.set(fa->GetUser());
   e->prev_pass.set(fa->GetPassword());
   e->prev_cwd = fa->GetCwd();

   // Login() keeps a live connection that belongs to the old credentials
   fa->Close();
   fa->Disconnect();
   fa->Login(user, pass);   // pass is NULL only for the anonymous login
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
   if(!has(user))
      return bad_arg("user name is required; use the anonymous login for none", "user");
   if(!password)
      return bad_arg("a user name requires a password; pass an empty password for a blank one", "password");
   if(!text_is_safe(user, false))
      return unsafe_text("user");
   if(!text_is_safe(password, false))
      return unsafe_text("password");

   FileAccess *fa = e->fa.get_non_const();
   // Login() and Connect() reset the cwd to "~", which would leave the confined directory
   if(is_local_access(fa))
      return bad_arg("file sessions have no login", "session_id");
   if(user[0] == '-' && (!strcmp(fa->GetProto(), "sftp") || !strcmp(fa->GetProto(), "fish")))
      return bad_arg("user name must not start with '-'", "user");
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
      return bad_arg("file sessions have no login", "session_id");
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
   if(!has(remote_path))
      return bad_arg("remote path is empty", "remote_path");
   if(!text_is_safe(remote_path, true))
      return unsafe_text("remote_path");
   if(url::is_url(remote_path))
      return bad_arg("remote path must be a directory name, not a URL", "remote_path");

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
   wanted.Change(dir.get(), false);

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
      return bad_arg("output pointer is null", "out_fa");
   if(e->state == LFTP_API_SESSION_VERIFYING)
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "session is being verified", "session_id");
   *out_fa = e->fa.get_non_const();
   return ApiStatus::Ok();
}

ApiStatus SessionSlotService::GetSessionLocalCwd(const char *session_id, xstring_c *out_local_cwd) const
{
   ApiStatus err;
   SessionEntry *e = FindEntry(session_id, 0, &err);
   if(!e)
      return err;
   if(!out_local_cwd)
      return bad_arg("output pointer is null", "out_local_cwd");
   out_local_cwd->set(nz(e->local_cwd.get()));
   return ApiStatus::Ok();
}

} // namespace lftp_api
