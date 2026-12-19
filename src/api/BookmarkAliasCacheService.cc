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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "api/BookmarkAliasCacheService.h"
#include "FileAccess.h"
#include "LsCache.h"
#include "ResMgr.h"
#include "alias.h"
#include "bookmark.h"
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

bool is_scheme_body(char c)
{
   return is_alpha_char(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
}

bool is_quote_or_bs(char c)
{
   return c == '"' || c == '\'' || c == '`' || c == '\\';
}

bool has_quote_or_bs(const char *s)
{
   for(; *s; s++) {
      if(is_quote_or_bs(*s))
         return true;
   }
   return false;
}

bool all_digits(const char *s, size_t len)
{
   for(size_t i = 0; i < len; i++) {
      if(s[i] < '0' || s[i] > '9')
         return false;
   }
   return true;
}

// true if `tok` (case-insensitive) is a prefix of `name` with at least `min_len` chars
bool is_prefix_of(const char *tok, const char *name, size_t min_len)
{
   size_t tl = strlen(tok);
   if(tl < min_len || tl > strlen(name))
      return false;
   return strncasecmp(tok, name, tl) == 0;
}

bool is_prefix_of_any(const char *tok, const char *const *names, size_t count, size_t min_len)
{
   for(size_t i = 0; i < count; i++) {
      if(is_prefix_of(tok, names[i], min_len))
         return true;
   }
   return false;
}

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))

const char *const kExecCommands[] = { "shell", "edit", "source", "module", "eval" };
const char *const kWrapperCommands[] = { "command", "local", "queue", "repeat", "at", "glob", "alias" };
const char *const kOpenCommands[] = { "open", "connect", "lftp" };

// ---------------------------------------------------------------------------
// Alias tokenizer
// ---------------------------------------------------------------------------

struct Tok {
   xstring gap;   // whitespace before the token
   xstring text;  // original text
   xstring out;   // redacted text
};

// Plain owning array of tokens (avoids xarray_p for purely internal storage).
class TokList {
   Tok *items;
   int n;

   TokList(const TokList &);
   TokList &operator=(const TokList &);

   static const char *skip_ws(const char *p)
   {
      while(*p == ' ' || *p == '\t')
         p++;
      return p;
   }
   static const char *skip_word(const char *p)
   {
      while(*p && *p != ' ' && *p != '\t')
         p++;
      return p;
   }

public:
   TokList() : items(0), n(0) {}
   ~TokList() { delete[] items; }
   int count() const { return n; }
   Tok *operator[](int i) { return &items[i]; }

   void parse(const char *v, xstring &trail)
   {
      int cnt = 0;
      for(const char *p = skip_ws(v); *p; p = skip_ws(skip_word(p)))
         cnt++;
      delete[] items;
      items = cnt > 0 ? new Tok[static_cast<size_t>(cnt)] : 0;
      n = cnt;
      const char *p = v;
      for(int i = 0; i < cnt; i++) {
         const char *s = skip_ws(p);
         const char *e = skip_word(s);
         items[i].gap.nset(p, static_cast<int>(s - p));
         items[i].text.nset(s, static_cast<int>(e - s));
         items[i].out.set(items[i].text.get());
         p = e;
      }
      const char *tail = skip_ws(p);
      trail.nset(p, static_cast<int>(tail - p));
   }
};

// ---------------------------------------------------------------------------
// Setting-name resolution (canonical ResType, following compatibility aliases)
// ---------------------------------------------------------------------------

const ResType *resolve_setting(const char *name_with_closure, xstring_c *closure_out)
{
   if(!ResType::types_by_name || !name_with_closure || !*name_with_closure)
      return 0;
   xstring base(name_with_closure);
   const char *slash = strchr(name_with_closure, '/');
   if(slash) {
      base.truncate(static_cast<size_t>(slash - name_with_closure));
      if(closure_out)
         closure_out->set(slash + 1);
   }
   const ResType *type = 0;
   const char *re_closure = 0;
   if(ResType::FindVar(base.get(), &type, &re_closure) || !type)
      return 0;
   for(int hops = 0; hops < 8 && type->IsAlias(); hops++) {
      const char *alias_c = type->GetAliasTarget();
      if(!alias_c)
         return 0;
      xstring ab(alias_c);
      const char *as = strchr(alias_c, '/');
      if(as) {
         ab.truncate(static_cast<size_t>(as - alias_c));
         if(closure_out)
            closure_out->set(as + 1);
      }
      type = ResType::types_by_name->lookup(ab.get());
      if(!type)
         return 0;
   }
   if(type->IsAlias())
      return 0;
   return type;
}

// ---------------------------------------------------------------------------
// Alias value redaction (read path only; never used for storage)
// ---------------------------------------------------------------------------

// Rule 6: mask the credentials of one token. Sets `fail` when the token
// cannot be understood and the whole value must be masked.
void redact_alias_token(const char *tok, xstring &out, bool &fail)
{
   const char *sep = strstr(tok, "://");
   if(sep) {
      const char *s0 = sep;
      while(s0 > tok && is_scheme_body(s0[-1]))
         s0--;
      while(s0 < sep && !is_alpha_char(*s0))
         s0++;
      if(s0 == sep) {
         fail = true;
         out.set("***");
         return;
      }
      for(const char *p = tok; p < s0; p++) {
         if(*p == ':' || *p == '@') {
            out.set("***");
            return;
         }
      }
      for(const char *q = sep; q; q = strstr(q + 3, "://")) {
         const char *a = q + 3;
         if(*a == '[')
            continue;
         const char *ae = a;
         while(*ae && *ae != '/')
            ae++;
         bool has_at = false;
         const char *colon = 0;
         for(const char *p = a; p < ae; p++) {
            if(*p == '@')
               has_at = true;
            else if(*p == ':' && !colon)
               colon = p;
         }
         if(!has_at && colon && !all_digits(colon + 1, static_cast<size_t>(ae - colon - 1)))
            fail = true;
      }
      ApiPolicy::RedactEmbeddedUrls(tok, out);
      return;
   }

   const char *last_at = strrchr(tok, '@');
   if(last_at) {
      const char *colon = static_cast<const char *>(memchr(tok, ':', static_cast<size_t>(last_at - tok)));
      if(colon) {
         out.nset(tok, static_cast<int>(colon + 1 - tok));
         out.append("***");
         out.append(last_at);
         return;
      }
   }
   out.set(tok);
}

// `-u` / `--user` argument: mask everything after the first ',' or ':'.
void mask_user_spec(const char *spec, xstring &out)
{
   if(strstr(spec, "://")) {
      out.set("***");
      return;
   }
   const char *sep = strpbrk(spec, ",:");
   if(sep) {
      out.nset(spec, static_cast<int>(sep + 1 - spec));
      out.append("***");
   } else {
      out.set(spec);
   }
}

bool is_known_plain_command(const char *cmd)
{
   static const char *const kKnown[] = {
      "ls", "cls", "nlist", "rels", "recls", "cd", "pwd", "lcd", "lpwd", "get", "put", "mget", "mput",
      "pget", "reget", "reput", "mirror", "rm", "mrm", "mv", "mkdir", "rmdir", "cat", "more", "zcat",
      "zmore", "bzcat", "bzmore", "du", "find", "close", "cache", "bookmark", "open", "connect", "lftp",
      "user", "login", "quote", "site", "set", "echo", "wait", "jobs", "exit", "quit", "bye", "touch",
      "chmod", "ln", "slot", "scache", "debug", "help", "version"
   };
   for(size_t i = 0; i < COUNT_OF(kKnown); i++) {
      if(!strcasecmp(cmd, kKnown[i]))
         return true;
   }
   return false;
}

void redact_open_args(TokList &t, bool &fail)
{
   int n = t.count();
   for(int i = 1; i < n && !fail; i++) {
      const char *s = t[i]->text.get();
      if(s[0] != '-') {
         redact_alias_token(s, t[i]->out, fail);
         continue;
      }
      if(!strcmp(s, "-u") || !strcmp(s, "--user")) {
         if(i + 1 >= n) {
            fail = true;
            return;
         }
         mask_user_spec(t[i + 1]->text.get(), t[i + 1]->out);
         i++;
      } else if(s[1] == 'u' && s[2]) {
         xstring m;
         mask_user_spec(s + 2, m);
         t[i]->out.set("-u");
         t[i]->out.append(m);
      } else if(!strncmp(s, "--user=", 7)) {
         xstring m;
         mask_user_spec(s + 7, m);
         t[i]->out.set("--user=");
         t[i]->out.append(m);
      } else if(!strcmp(s, "--password")) {
         if(i + 1 >= n) {
            fail = true;
            return;
         }
         t[i + 1]->out.set("***");
         i++;
      } else if(!strncmp(s, "--password=", 11)) {
         t[i]->out.set("--password=***");
      } else if(!strcmp(s, "-p") || !strcmp(s, "--port") || !strcmp(s, "-s") || !strcmp(s, "--slot")) {
         if(i + 1 >= n || t[i + 1]->text.get()[0] == '-') {
            fail = true;
            return;
         }
         redact_alias_token(t[i + 1]->text.get(), t[i + 1]->out, fail);
         i++;
      } else if(!strncmp(s, "--port=", 7) || !strncmp(s, "--slot=", 7)) {
         redact_alias_token(s, t[i]->out, fail);
      } else if(!strcmp(s, "-B") || !strcmp(s, "--no-bookmark") || !strcmp(s, "-d")
             || !strcmp(s, "--debug") || !strcmp(s, "--env-password")) {
         // harmless flags
      } else {
         fail = true;
      }
   }
}

void redact_set_args(TokList &t, bool &fail)
{
   int n = t.count();
   if(n < 2)
      return;
   const char *name = t[1]->text.get();
   if(name[0] == '-') {
      fail = true;
      return;
   }
   const ResType *type = resolve_setting(name, 0);
   bool secret = !type || ApiPolicy::IsSecretSetting(type->name);
   for(int i = 2; i < n && !fail; i++) {
      if(secret) {
         t[i]->out.set("***");
         continue;
      }
      xstring red;
      ApiPolicy::RedactSettingValue(type->name, t[i]->text.get(), red);
      redact_alias_token(red.get(), t[i]->out, fail);
   }
}

void redact_alias_value(const char *value, xstring &out)
{
   out.set("");
   if(!value || !*value)
      return;

   for(const char *p = value; *p; p++) {
      if(is_quote_or_bs(*p) || *p == '#' || (is_ctl(*p) && *p != '\t') || strchr(";|&><()", *p)) {
         out.set("***");
         return;
      }
   }

   TokList t;
   xstring trail;
   t.parse(value, trail);
   if(t.count() == 0) {
      out.set(value);
      return;
   }

   const char *cmd = t[0]->text.get();
   if(!is_known_plain_command(cmd) || Alias::Find(cmd)) {
      out.set("***");
      return;
   }

   bool fail = false;
   int n = t.count();
   if(!strcasecmp(cmd, "user") || !strcasecmp(cmd, "login")) {
      for(int i = 1; i < n && !fail; i++) {
         if(i == 1)
            redact_alias_token(t[i]->text.get(), t[i]->out, fail);
         else
            t[i]->out.set("***");
      }
   } else if(!strcasecmp(cmd, "quote") || !strcasecmp(cmd, "site")) {
      for(int i = 1; i < n; i++)
         t[i]->out.set("***");
   } else if(!strcasecmp(cmd, "open") || !strcasecmp(cmd, "connect") || !strcasecmp(cmd, "lftp")) {
      redact_open_args(t, fail);
   } else if(!strcasecmp(cmd, "set")) {
      redact_set_args(t, fail);
   } else {
      for(int i = 1; i < n && !fail; i++)
         redact_alias_token(t[i]->text.get(), t[i]->out, fail);
   }

   if(fail) {
      out.set("***");
      return;
   }
   for(int i = 0; i < n; i++) {
      out.append(t[i]->gap);
      out.append(t[i]->out);
   }
   out.append(trail);
}

// ---------------------------------------------------------------------------
// Alias host-execution guard
// ---------------------------------------------------------------------------

ApiStatus alias_denied()
{
   return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED,
                           "alias value is not permitted by policy", "value");
}

bool is_exec_word(const char *tok)
{
   return is_prefix_of_any(tok, kExecCommands, COUNT_OF(kExecCommands), 2);
}

bool open_option_is_dangerous(const char *s)
{
   if(s[0] != '-')
      return false;
   if(s[1] == '-') {
      const char *name = s + 2;
      size_t len = strcspn(name, "=");
      return len > 0 && len <= strlen("execute") && strncmp(name, "execute", len) == 0;
   }
   for(const char *p = s + 1; *p; p++) {
      if(*p == 'e' || *p == 'c' || *p == 'f')
         return true;
      if(*p == 'u' || *p == 'p' || *p == 's')
         break;
   }
   return false;
}

ApiStatus check_alias_host_exec(const ApiPolicy &policy, const char *value)
{
   if(strpbrk(value, ";|&><`()"))
      return alias_denied();

   TokList t;
   xstring trail;
   t.parse(value, trail);
   int n = t.count();
   if(n == 0)
      return alias_denied();

   const char *lead = t[0]->text.get();
   if(lead[0] == '!' || has_quote_or_bs(lead) || is_exec_word(lead))
      return alias_denied();

   if(is_prefix_of_any(lead, kWrapperCommands, COUNT_OF(kWrapperCommands), 2)) {
      for(int i = 1; i < n; i++) {
         const char *s = t[i]->text.get();
         if(s[0] == '!' || has_quote_or_bs(s) || is_exec_word(s))
            return alias_denied();
      }
   }

   if(is_prefix_of_any(lead, kOpenCommands, COUNT_OF(kOpenCommands), 1)) {
      for(int i = 1; i < n; i++) {
         const char *s = t[i]->text.get();
         if(has_quote_or_bs(s) || open_option_is_dangerous(s))
            return alias_denied();
      }
   }

   if(is_prefix_of(lead, "bookmark", 2) && n >= 2) {
      const char *sub = t[1]->text.get();
      if(has_quote_or_bs(sub) || is_prefix_of(sub, "edit", 1))
         return alias_denied();
   }

   if(strcasecmp(lead, "set") == 0 || strcasecmp(lead, "se") == 0) {
      if(n >= 2) {
         const char *name = t[1]->text.get();
         if(name[0] == '-' || has_quote_or_bs(name))
            return alias_denied();
         xstring_c closure;
         const ResType *type = resolve_setting(name, &closure);
         if(!type)
            return alias_denied();
         ApiStatus st = policy.CheckSettingWrite(type->name, closure.get(), n >= 3 ? t[2]->text.get() : 0);
         if(!st.ok())
            return alias_denied();
      }
   }

   return ApiStatus::Ok();
}

bool valid_alias_name(const char *name)
{
   if(!name || !*name)
      return false;
   for(const char *p = name; *p; p++) {
      unsigned char c = static_cast<unsigned char>(*p);
      if(c <= 0x20 || c == 0x7f || strchr("\"'\\`<>|;&()", *p))
         return false;
   }
   return true;
}

// ---------------------------------------------------------------------------
// Bookmarks
// ---------------------------------------------------------------------------

bool valid_bookmark_name(const char *name)
{
   if(!name || !*name)
      return false;
   for(const char *p = name; *p; p++) {
      unsigned char c = static_cast<unsigned char>(*p);
      if(c <= 0x20 || c == 0x7f || strchr("\"'\\`", *p))
         return false;
   }
   return strstr(name, "://") == 0;
}

ApiStatus bad_name(const char *field)
{
   return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "invalid name", field);
}

ApiStatus invalid_url(const char *msg)
{
   return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, msg, "url");
}

// Validates `url` (never echoing it in errors) and parses it into `u`.
ApiStatus validate_bookmark_url(const ApiPolicy &policy, const char *url, ParsedURL &u)
{
   if(!url || !*url)
      return invalid_url("url is empty");

   for(const char *p = url; *p; p++) {
      if(is_ctl(*p) || *p == ' ' || strchr(";|&`$<>", *p))
         return invalid_url("url contains forbidden characters");
      if(p[0] == '%' && p[1] == '0' && p[2] == '0')
         return invalid_url("url contains an encoded NUL");
   }

   const char *p = url;
   if(!is_alpha_char(*p))
      return invalid_url("url must start with a scheme");
   while(is_scheme_body(*p))
      p++;
   if(*p != ':')
      return invalid_url("url must start with a scheme");
   xstring scheme;
   scheme.nset(url, static_cast<int>(p - url));
   ApiStatus st = policy.CheckProtocol(scheme.get());
   if(!st.ok())
      return st;

   u.parse(url, true);
   if(u.path.length() != strlen(u.path.get()))
      return invalid_url("url contains an embedded NUL");

   if(!xstrcasecmp(u.proto, "file")) {
      if(u.host && *u.host && strcasecmp(u.host, "localhost") != 0)
         return invalid_url("file url must not name a remote host");
      if(u.path.length() == 0 || u.path.get()[0] != '/')
         return invalid_url("file url requires an absolute path");
      xstring_c canonical;
      return policy.ValidateLocalPath(u.path.get(), &canonical);
   }

   if(!u.host || !*u.host)
      return invalid_url("url requires a host");
   return ApiStatus::Ok();
}

void redact_bookmark_url(const char *stored, xstring &out)
{
   out.set("");
   if(!stored || !*stored)
      return;
   bool doubtful = !strncasecmp(stored, "bm:", 3) || !strncasecmp(stored, "slot:", 5)
                || (!strstr(stored, "://") && strchr(stored, '@'));
   for(const char *p = stored; !doubtful && *p; p++) {
      if(is_ctl(*p) || *p == ' ')
         doubtful = true;
   }
   if(doubtful) {
      out.set("***");
      return;
   }
   ApiPolicy::RedactUrl(stored, out);
}

int cmp_bookmark(const ApiBookmarkEntry **a, const ApiBookmarkEntry **b)
{
   return strcmp((*a)->name.get(), (*b)->name.get());
}

} // namespace

BookmarkAliasCacheService::BookmarkAliasCacheService(const ApiPolicy &pol)
   : policy(pol)
{
}

BookmarkAliasCacheService::~BookmarkAliasCacheService()
{
}

ApiStatus BookmarkAliasCacheService::ListBookmarks(xarray_p<ApiBookmarkEntry> &out) const
{
   out.truncate();
   (void)lftp_bookmarks.Lookup("");   // triggers the auto-sync refresh
   lftp_bookmarks.KeyValueDB::Rewind();
   for(const char *k = lftp_bookmarks.CurrentKey(); k; k = lftp_bookmarks.CurrentKey()) {
      ApiBookmarkEntry *e = new ApiBookmarkEntry;
      e->name.set(k);
      xstring red;
      redact_bookmark_url(lftp_bookmarks.CurrentValue(), red);
      e->url.set(red.get());
      out.append(e);
      lftp_bookmarks.Next();
   }
   out.qsort(cmp_bookmark);
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::GetBookmark(const char *name, ApiBookmarkEntry *out) const
{
   if(!valid_bookmark_name(name))
      return bad_name("name");
   if(!out)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "output pointer is null", "out");
   const char *v = lftp_bookmarks.Lookup(name);
   if(!v)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "bookmark not found", "name");
   xstring red;
   redact_bookmark_url(v, red);
   out->name.set(name);
   out->url.set(red.get());
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::SetBookmark(const char *name, const char *url, bool save_password)
{
   if(!valid_bookmark_name(name))
      return bad_name("name");
   ParsedURL u;
   ApiStatus st = validate_bookmark_url(policy, url, u);
   if(!st.ok())
      return st;

   xstring stored(url);
   if(u.pass && !save_password && !ResMgr::QueryBool("bmk:save-passwords", u.host)) {
      u.pass.set(0);
      stored.set("");
      u.CombineTo(stored);
   }
   lftp_bookmarks.Add(name, stored.get());
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::DeleteBookmark(const char *name)
{
   if(!valid_bookmark_name(name))
      return bad_name("name");
   if(!lftp_bookmarks.Lookup(name))
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "bookmark not found", "name");
   lftp_bookmarks.Remove(name);
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::LookupValidatedBookmarkRawUrl(const char *name, xstring_c *raw_url_out) const
{
   if(!valid_bookmark_name(name))
      return bad_name("name");
   if(!raw_url_out)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "output pointer is null", "raw_url_out");
   const char *v = lftp_bookmarks.Lookup(name);
   if(!v)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "bookmark not found", "name");
   ParsedURL u;
   ApiStatus st = validate_bookmark_url(policy, v, u);
   if(!st.ok())
      return st;
   raw_url_out->set(v);
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::ListAliases(xarray_p<ApiAliasEntry> &out) const
{
   out.truncate();
   for(const Alias *a = Alias::First(); a; a = a->Next()) {
      ApiAliasEntry *e = new ApiAliasEntry;
      e->name.set(a->Name());
      xstring red;
      redact_alias_value(a->Value(), red);
      e->value.set(red.get());
      out.append(e);
   }
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::GetAlias(const char *name, ApiAliasEntry *out) const
{
   if(!valid_alias_name(name))
      return bad_name("name");
   if(!out)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "output pointer is null", "out");
   const char *v = Alias::Find(name);
   if(!v)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "alias not found", "name");
   xstring red;
   redact_alias_value(v, red);
   out->name.set(name);
   out->value.set(red.get());
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::SetAlias(const char *name, const char *value)
{
   if(!valid_alias_name(name))
      return bad_name("name");
   if(!value || !*value)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "alias value is empty", "value");
   bool blank = true;
   for(const char *p = value; *p; p++) {
      if(is_ctl(*p) && *p != '\t')
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "alias value contains control characters", "value");
      if(*p != ' ' && *p != '\t')
         blank = false;
   }
   if(blank)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "alias value is empty", "value");

   if(!policy.AllowsHostExec()) {
      ApiStatus st = check_alias_host_exec(policy, value);
      if(!st.ok())
         return st;
   }
   Alias::Add(name, value);
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::DeleteAlias(const char *name)
{
   if(!valid_alias_name(name))
      return bad_name("name");
   if(!Alias::Find(name))
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "alias not found", "name");
   Alias::Del(name);
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::GetCacheStatus(ApiCacheStatus *out) const
{
   if(!out)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "output pointer is null", "out");
   if(!FileAccess::cache)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "listing cache is not initialized", "cache");
   long bytes = 0, max_bytes = 0;
   int count = 0;
   bool enabled = false;
   FileAccess::cache->GetStats(&bytes, &count, &max_bytes, &enabled);
   out->enabled = enabled;
   out->bytes_used = bytes;
   out->entry_count = count;
   out->max_bytes = max_bytes;
   out->expire.set(static_cast<const char *>(ResMgr::Query("cache:expire", 0)));
   out->expire_negative.set(static_cast<const char *>(ResMgr::Query("cache:expire-negative", 0)));
   out->cache_empty_listings = ResMgr::QueryBool("cache:cache-empty-listings", 0);
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::FlushCache()
{
   if(!FileAccess::cache)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "listing cache is not initialized", "cache");
   FileAccess::cache->Flush();
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::ConfigureCache(int enable_tri, long max_bytes, const char *expire,
                                                    const char *expire_negative, int cache_empty_tri)
{
   if(!FileAccess::cache)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "listing cache is not initialized", "cache");
   if(enable_tri < -1 || enable_tri > 1)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "enable must be -1, 0 or 1", "enable");
   if(cache_empty_tri < -1 || cache_empty_tri > 1)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "cache_empty must be -1, 0 or 1", "cache_empty");
   if(max_bytes < -1)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "max_bytes must be >= -1", "max_bytes");

   if(expire) {
      xstring_c v(expire);
      if(ResMgr::TimeIntervalValidate(&v))
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "invalid expire interval", "expire");
   }
   if(expire_negative) {
      xstring_c v(expire_negative);
      if(ResMgr::TimeIntervalValidate(&v))
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "invalid expire_negative interval", "expire_negative");
   }

   struct Change {
      const char *name;
      xstring_c value;   // new value; unset means unchanged
      xstring_c old_value;
   } changes[5];
   changes[0].name = "cache:enable";
   changes[1].name = "cache:size";
   changes[2].name = "cache:expire";
   changes[3].name = "cache:expire-negative";
   changes[4].name = "cache:cache-empty-listings";
   if(enable_tri >= 0)
      changes[0].value.set(enable_tri ? "yes" : "no");
   if(max_bytes >= 0) {
      xstring num;
      num.setf("%ld", max_bytes);
      changes[1].value.set(num.get());
   }
   if(expire)
      changes[2].value.set(expire);
   if(expire_negative)
      changes[3].value.set(expire_negative);
   if(cache_empty_tri >= 0)
      changes[4].value.set(cache_empty_tri ? "yes" : "no");

   int applied = 0;
   const char *err = 0;
   int failed_idx = -1;
   for(int i = 0; i < 5 && !err; i++) {
      if(!changes[i].value)
         continue;
      changes[i].old_value.set(static_cast<const char *>(ResMgr::Query(changes[i].name, 0)));
      err = ResMgr::Set(changes[i].name, 0, changes[i].value.get());
      if(err)
         failed_idx = i;
      else
         applied++;
   }
   if(err) {
      for(int i = 0; i < failed_idx; i++) {
         if(changes[i].value && changes[i].old_value)
            (void)ResMgr::Set(changes[i].name, 0, changes[i].old_value.get());
      }
      (void)applied;
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "invalid cache setting value", changes[failed_idx].name);
   }

   FileAccess::cache->Trim();
   return ApiStatus::Ok();
}

} // namespace lftp_api
