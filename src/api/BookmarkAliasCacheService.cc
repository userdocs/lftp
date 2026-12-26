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
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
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


bool is_hex_digit(char c)
{
   return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int hex_value(char c)
{
   if(c >= '0' && c <= '9')
      return c - '0';
   if(c >= 'a' && c <= 'f')
      return c - 'a' + 10;
   return c - 'A' + 10;
}

ApiStatus validate_bookmark_url(const ApiPolicy &policy, const char *url, ParsedURL &u);

bool all_digits(const char *s, size_t len)
{
   for(size_t i = 0; i < len; i++) {
      if(s[i] < '0' || s[i] > '9')
         return false;
   }
   return true;
}

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))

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
         const char *ae = a;
         while(*ae && *ae != '/')
            ae++;
         if(ApiPolicy::IsIpv6Authority(a, static_cast<size_t>(ae - a)))
            continue;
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

// `next` follows a -u value without a separator, so it can be the rest of a value
// split by a space: "my user:pw". A host with a port cannot be told from it.
bool may_be_split_user_spec(const char *spec, const char *next)
{
   if(strpbrk(spec, ",:"))
      return false;
   const char *colon = strchr(next, ':');
   return colon && strncmp(colon, "://", 3) != 0;
}

const char plain_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-";

bool is_plain_word(const char *s)
{
   return *s && s[strspn(s, plain_chars)] == 0;
}

// Nothing, or a path of plain characters.
bool is_plain_path(const char *s)
{
   if(*s != '/')
      return *s == 0;
   while(*s == '/' || *s == '~') {
      s++;
      s += strspn(s, plain_chars);
   }
   return *s == 0;
}

// [user@]host[:port][/path] in plain characters, or [IPv6 address][:port]. Not a
// URL: the end of a password can hold "://" as well.
bool is_plain_site(const char *s)
{
   if(s[0] == '[')
      return !strchr(s, '%') && ApiPolicy::IsIpv6Authority(s, strlen(s));
   size_t n = strspn(s, plain_chars);
   if(n > 0 && s[n] == '@') {
      s += n + 1;
      n = strspn(s, plain_chars);
   }
   if(n == 0)
      return false;
   s += n;
   if(*s == ':') {
      n = strspn(s + 1, "0123456789");
      if(n == 0)
         return false;
      s += n + 1;
   }
   return is_plain_path(s);
}

// Whether a site in plain form, without a login, is clearly one and not what is
// left of a password: an IP address, "localhost" or a dotted host name.
bool is_clear_site(const char *s)
{
   if(s[0] == '[') {
      const char *end = strchr(s, ']');
      xstring a;
      a.nset(s + 1, end ? static_cast<int>(end - s - 1) : 0);
      struct in6_addr addr;
      return inet_pton(AF_INET6, a.get(), &addr) == 1;
   }
   size_t n = strcspn(s, ":/");
   if(n == 9 && !strncasecmp(s, "localhost", 9))
      return true;
   xstring name;
   name.nset(s, static_cast<int>(n));
   struct in_addr v4;
   if(inet_pton(AF_INET, name.get(), &v4) == 1)
      return true;
   // at least two labels, none empty, and a letter in the last one
   if(n > 0 && s[n - 1] == '.')
      n--;   // the final dot of a full name
   int dots = 0;
   bool letter = false;
   for(size_t i = 0; i < n; i++) {
      if(s[i] == '.') {
         if(i == 0 || s[i - 1] == '.' || i + 1 == n)
            return false;
         dots++;
         letter = false;
      } else if(is_alpha_char(s[i])) {
         letter = true;
      }
   }
   return dots > 0 && letter;
}

// Whether a URL which follows a password is clearly one: a known protocol, a
// host which is_clear_site accepts and no '@' in the path. Its own login is
// masked. `shown`, if given, gets what may be shown of such a URL: its login is
// "***", and so is a path which is not in plain characters (with a query, say).
bool is_clear_url(const char *s, xstring *shown = 0)
{
   static const char *const kSchemes[] = { "ftp", "ftps", "sftp", "fish", "http", "https", "hftp" };
   const char *sep = strstr(s, "://");
   if(!sep)
      return false;
   xstring scheme;
   scheme.nset(s, static_cast<int>(sep - s));
   bool known = false;
   for(size_t i = 0; i < COUNT_OF(kSchemes) && !known; i++)
      known = !strcasecmp(scheme.get(), kSchemes[i]);
   const char *authority = sep + 3;
   const char *end = authority + strcspn(authority, "/");
   if(!known || strchr(end, '@'))
      return false;
   const char *host = authority;
   for(const char *p = authority; p < end; p++) {
      if(*p == '@')
         host = p + 1;
   }
   xstring site;
   site.nset(host, static_cast<int>(end - host));
   if(!is_plain_site(site.get()) || !is_clear_site(site.get()))
      return false;
   if(shown) {
      shown->nset(s, static_cast<int>(authority - s));
      if(host != authority)
         shown->append("***@");
      shown->append(site);
      shown->append(is_plain_path(end) ? end : "/***");
   }
   return true;
}

// What a word which follows a password shows: a clear site or URL, of a word
// with '@' only what follows it if that is a clear site, and else nothing.
void redact_after_password(const char *s, xstring &out, bool &fail)
{
   if(is_clear_url(s, &out))
      return;
   const char *at = strrchr(s, '@');
   const bool clear = is_clear_site(at ? at + 1 : s);
   if(clear && !at) {
      redact_alias_token(s, out, fail);
      return;
   }
   out.set("***");
   if(clear)
      out.append(at);
}

// A `-u` value with a separator and nothing behind it.
bool has_empty_password(const char *spec)
{
   const char *sep = strpbrk(spec, ",:");
   return sep && !sep[1];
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
      "cls", "recls", "ls", "rels", "nlist", "renlist", "cd", "pwd", "lpwd", "du", "find", "rm", "rmdir",
      "mrm", "mkdir", "mv", "ln", "chmod", "cat", "close", "open", "connect", "user", "login", "anon",
      "set", "cache", "scache", "slot", "jobs", "kill", "wait", "fg", "exit", "quit", "bye", "echo",
      "help", "version", "get", "put", "mget", "mput", "pget", "reget", "reput", "mirror", "lcd"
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
   // open takes one site. After an option with a user or a password, another
   // argument can be the rest of a password split by a space ("my user,pw" too), so
   // it must have the plain form of a site (after a password it may be a clear
   // URL), and the value of a later option that of a plain word (a number for a
   // port). After a password it is masked unless it clearly is a site: "pa ss" is
   // not told from a password and a host of one word. After an empty password the
   // next word is the password, whatever it looks like.
   bool secret = false;
   bool have_user = false;
   bool have_password = false;
   bool after_password = false;
   bool empty_password = false;
   int positional = 0;
   for(int i = 1; i < n && !fail; i++) {
      const char *s = t[i]->text.get();
      if(s[0] != '-') {
         if(++positional > 1 || strchr(s, ',')
            || (secret && !is_plain_site(s) && !(after_password && is_clear_url(s)))) {
            fail = true;
            return;
         }
         if(empty_password)
            t[i]->out.set("***");
         else if(after_password)
            redact_after_password(s, t[i]->out, fail);
         else
            redact_alias_token(s, t[i]->out, fail);
         empty_password = false;
         continue;
      }
      const bool user_option = s[1] == 'u' || !strncmp(s, "--user", 6);
      const bool password_option = !strncmp(s, "--password", 10);
      if((user_option && (have_user || have_password)) || (password_option && have_password)) {
         fail = true;
         return;
      }
      have_user = have_user || user_option;
      have_password = have_password || password_option;
      secret = have_user || have_password;
      if(!strcmp(s, "-u") || !strcmp(s, "--user")) {
         if(i + 1 >= n) {
            fail = true;
            return;
         }
         if(i + 2 < n && may_be_split_user_spec(t[i + 1]->text.get(), t[i + 2]->text.get())) {
            fail = true;
            return;
         }
         after_password = after_password || strpbrk(t[i + 1]->text.get(), ",:") != 0;
         empty_password = has_empty_password(t[i + 1]->text.get());
         mask_user_spec(t[i + 1]->text.get(), t[i + 1]->out);
         i++;
      } else if(s[1] == 'u' && s[2]) {
         if(i + 1 < n && may_be_split_user_spec(s + 2, t[i + 1]->text.get())) {
            fail = true;
            return;
         }
         after_password = after_password || strpbrk(s + 2, ",:") != 0;
         empty_password = has_empty_password(s + 2);
         xstring m;
         mask_user_spec(s + 2, m);
         t[i]->out.set("-u");
         t[i]->out.append(m);
      } else if(!strncmp(s, "--user=", 7)) {
         if(i + 1 < n && may_be_split_user_spec(s + 7, t[i + 1]->text.get())) {
            fail = true;
            return;
         }
         after_password = after_password || strpbrk(s + 7, ",:") != 0;
         empty_password = has_empty_password(s + 7);
         xstring m;
         mask_user_spec(s + 7, m);
         t[i]->out.set("--user=");
         t[i]->out.append(m);
      } else if(!strcmp(s, "--password")) {
         if(i + 1 >= n) {
            fail = true;
            return;
         }
         after_password = true;
         t[i + 1]->out.set("***");
         i++;
      } else if(!strncmp(s, "--password=", 11)) {
         empty_password = !s[11];
         after_password = true;
         t[i]->out.set("--password=***");
      } else if(!strcmp(s, "-p") || !strcmp(s, "--port") || !strcmp(s, "-s") || !strcmp(s, "--slot")) {
         const bool port = !strcmp(s, "-p") || !strcmp(s, "--port");
         if(i + 1 >= n || t[i + 1]->text.get()[0] == '-'
            || (secret && !is_plain_word(t[i + 1]->text.get()))) {
            fail = true;
            return;
         }
         const char *v = t[i + 1]->text.get();
         if(after_password && port && !all_digits(v, strlen(v))) {
            fail = true;
            return;
         }
         if(after_password && !port)
            t[i + 1]->out.set("***");
         else
            redact_alias_token(v, t[i + 1]->out, fail);
         i++;
      } else if(!strncmp(s, "--port=", 7) || !strncmp(s, "--slot=", 7)) {
         const bool port = s[2] == 'p';
         if((secret && !is_plain_word(s + 7))
            || (after_password && port && !all_digits(s + 7, strlen(s + 7)))) {
            fail = true;
            return;
         }
         if(after_password && !port)
            t[i]->out.set("--slot=***");
         else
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
   bool secret = !type || ApiPolicy::IsSecretSetting(type->name)
               || ApiPolicy::ClassifySetting(type->name) == LFTP_API_TIER_3_HOST_EXEC;
   if(type && ApiPolicy::IsUrlCredentialSetting(type->name) && n > 3) {
      fail = true;
      return;
   }
   const char *slash = strchr(name, '/');
   if(!type) {
      // a plain unknown name stays readable; anything more can hold a login
      if(slash || strchr(name, '@'))
         t[1]->out.set("***");
   } else if(slash) {
      xstring closure;
      redact_alias_token(slash + 1, closure, fail);
      t[1]->out.nset(name, static_cast<int>(slash + 1 - name));
      t[1]->out.append(closure);
   }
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
   // A password split by a space: ':' in one argument, '@' in a later one.
   // A setting name has its own ':', so for set only its closure counts.
   bool has_colon = false;
   int first = 1;
   if(!strcasecmp(cmd, "set") && n > 1) {
      const char *name = t[1]->text.get();
      if(resolve_setting(name, 0)) {
         const char *slash = strchr(name, '/');
         has_colon = slash && strchr(slash + 1, ':');
         first = 2;
      }
   }
   for(int i = first; i < n; i++) {
      const char *s = t[i]->text.get();
      if(has_colon && strchr(s, '@')) {
         out.set("***");
         return;
      }
      if(strchr(s, ':'))
         has_colon = true;
   }
   if(!strcasecmp(cmd, "user") || !strcasecmp(cmd, "login")) {
      for(int i = 1; i < n && !fail; i++) {
         if(i == 1)
            redact_alias_token(t[i]->text.get(), t[i]->out, fail);
         else
            t[i]->out.set("***");
      }
   } else if(!strcasecmp(cmd, "open") || !strcasecmp(cmd, "connect")) {
      redact_open_args(t, fail);
   } else if(!strcasecmp(cmd, "set")) {
      redact_set_args(t, fail);
   } else {
      for(int i = 1; i < n && !fail; i++) {
         if(!strcasecmp(cmd, "mirror") && !strncmp(t[i]->text.get(), "--on", 4))
            fail = true;
         else
            redact_alias_token(t[i]->text.get(), t[i]->out, fail);
      }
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

const char *const kAliasAllowedCommands[] = {
   "cls", "recls", "ls", "rels", "nlist", "renlist", "cd", "pwd", "lpwd", "du", "find", "rm", "rmdir",
   "mrm", "mkdir", "mv", "ln", "chmod", "cat", "close", "open", "connect", "user", "login", "anon",
   "set", "cache", "scache", "slot", "jobs", "kill", "wait", "fg", "exit", "quit", "bye", "echo",
   "help", "version"
};

// Every built-in command name (src/commands.cc tables plus the mirror, torrent
// and sleep modules). An alias may not be named like one of them, otherwise it
// could shadow an allowlisted command.
const char *const kBuiltinCommandNames[] = {
   "!", "(", "?", "alias", "anon", "at", "bookmark", "bye", "cache", "cat", "cd", "chmod", "close", "cls",
   "connect", "command", "debug", "du", "echo", "edit", "eval", "exit", "fg", "find", "get", "get1", "glob",
   "help", "jobs", "kill", "lcd", "lftp", "ln", "local", "login", "lpwd", "ls", "mget", "mirror", "mkdir",
   "mmv", "module", "more", "mput", "mrm", "mv", "nlist", "open", "pget", "put", "pwd", "queue", "quit",
   "quote", "recls", "reget", "rels", "renlist", "repeat", "reput", "rm", "rmdir", "scache", "set", "shell",
   "site", "sleep", "slot", "source", "suspend", "torrent", "user", "version", "wait", "zcat", "zmore",
   "bzcat", "bzmore", "tasks", "subsh", "add"
};

bool name_in(const char *s, const char *const *list, size_t count)
{
   for(size_t i = 0; i < count; i++) {
      if(strcasecmp(s, list[i]) == 0)
         return true;
   }
   return false;
}

bool token_has_explicit_scheme(const char *s)
{
   return strstr(s, "://") != 0 || !strncasecmp(s, "file:", 5)
       || !strncasecmp(s, "bm:", 3) || !strncasecmp(s, "slot:", 5);
}

// Scheme-less open/connect target (host, host:port, user:pw@host/dir, bookmark
// name): the decoded host part must be a safe host name.
bool schemeless_target_host_ok(const char *tok)
{
   const char *slash = strchr(tok, '/');
   xstring auth;
   auth.nset(tok, static_cast<int>(slash ? static_cast<size_t>(slash - tok) : strlen(tok)));
   const char *at = strrchr(auth.get(), '@');
   xstring host(at ? at + 1 : auth.get());
   if(host.get()[0] == '[') {
      const char *close = strchr(host.get(), ']');
      if(!close)
         return false;
      host.truncate(static_cast<size_t>(close - host.get()) + 1);
   } else {
      const char *first = strchr(host.get(), ':');
      if(first && !strchr(first + 1, ':'))
         host.truncate(static_cast<size_t>(first - host.get()));
   }
   host.url_decode();
   return ApiPolicy::CheckHost(host.get()).ok();
}

// open/connect options: only the listed forms; option arguments must not
// themselves look like options.
bool open_options_ok(TokList &t)
{
   int n = t.count();
   for(int i = 1; i < n; i++) {
      const char *s = t[i]->text.get();
      if(s[0] != '-') {
         if(!token_has_explicit_scheme(s) && !schemeless_target_host_ok(s))
            return false;
         continue;
      }
      if(!strcmp(s, "-u") || !strcmp(s, "-p") || !strcmp(s, "-s") || !strcmp(s, "--user")
      || !strcmp(s, "--password") || !strcmp(s, "--port") || !strcmp(s, "--slot")) {
         if(i + 1 >= n || t[i + 1]->text.get()[0] == '-')
            return false;
         i++;
      } else if(((s[1] == 'u' || s[1] == 'p') && s[2])   // -uX / -pN
             || !strncmp(s, "--user=", 7) || !strncmp(s, "--password=", 11)
             || !strncmp(s, "--port=", 7) || !strncmp(s, "--slot=", 7)
             || !strcmp(s, "-B") || !strcmp(s, "--no-bookmark") || !strcmp(s, "-d")
             || !strcmp(s, "--debug") || !strcmp(s, "--env-password")) {
         // accepted: attached-argument forms and flags
      } else {
         return false;
      }
   }
   return true;
}

ApiStatus check_alias_host_exec(const ApiPolicy &policy, const char *value)
{
   // 1. no quoting, escapes, comments, history/shell escapes or metacharacters
   for(const char *p = value; *p; p++) {
      if(is_quote_or_bs(*p) || *p == '#' || *p == '!' || strchr(";|&><()", *p))
         return alias_denied();
   }

   TokList t;
   xstring trail;
   t.parse(value, trail);
   int n = t.count();
   if(n == 0)
      return alias_denied();

   // 2. exact allowlisted command, not itself an alias
   const char *lead = t[0]->text.get();
   if(!name_in(lead, kAliasAllowedCommands, COUNT_OF(kAliasAllowedCommands)) || Alias::Find(lead))
      return alias_denied();

   // explicit-scheme targets (any command) must pass the bookmark URL validation
   for(int i = 1; i < n && strcasecmp(lead, "set") != 0; i++) {
      const char *s = t[i]->text.get();
      if(token_has_explicit_scheme(s)) {
         ParsedURL u;
         if(!validate_bookmark_url(policy, s, u).ok())
            return alias_denied();
      }
   }

   // 4. open/connect option allowlist
   if(!strcasecmp(lead, "open") || !strcasecmp(lead, "connect")) {
      if(!open_options_ok(t))
         return alias_denied();
   }

   // 5. set: plain resolvable setting name, policy checked on the joined value
   if(!strcasecmp(lead, "set")) {
      if(n < 2)
         return alias_denied();
      const char *name = t[1]->text.get();
      if(name[0] == '-')
         return alias_denied();
      xstring_c closure;
      const ResType *type = resolve_setting(name, &closure);
      if(!type)
         return alias_denied();
      xstring joined;
      for(int i = 2; i < n; i++) {
         if(i > 2)
            joined.append(' ');
         joined.append(t[i]->text.get());
      }
      ApiStatus st = policy.CheckSettingWrite(type->name, closure.get(), n > 2 ? joined.get() : 0);
      if(!st.ok())
         return alias_denied();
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

bool too_long(const char *s)
{
   return s && strlen(s) > kMaxStoreTextBytes;
}

ApiStatus text_too_long(const char *field)
{
   return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "string is too long", field);
}

// The result of Bookmark::Sync, Add or Remove; never holds the path. `note`:
// see Bookmark::FailureNote.
ApiStatus bookmark_file_status(int err, const char *what, const char *note = 0)
{
   if(!err)
      return ApiStatus::Ok();
   if(err == EAGAIN && !note)
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "the bookmark file is in use");
   xstring msg(what);
   msg.append(": ");
   msg.append(strerror(err));
   if(note) {
      msg.append("; ");
      msg.append(note);
   }
   const bool denied = err == EACCES || err == EPERM || err == EROFS;
   return ApiStatus::Error(denied ? LFTP_API_ERR_POLICY_DENIED : LFTP_API_ERR_INTERNAL, msg, 0, err);
}

// Brings the bookmarks in memory up to date without waiting for a lock.
ApiStatus sync_bookmarks()
{
   return bookmark_file_status(lftp_bookmarks.Sync(false), "cannot read the bookmark file");
}

// The result of Bookmark::Add or Remove.
ApiStatus bookmark_change_status(int err)
{
   return bookmark_file_status(err, "cannot write the bookmark file", lftp_bookmarks.FailureNote());
}

ApiStatus bad_name(const char *field)
{
   return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "invalid name", field);
}

ApiStatus invalid_url(const char *msg)
{
   return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, msg, "url");
}

// Cuts ":password" out of the authority of a "scheme://user:password@host" URL,
// leaving every other byte untouched. Returns false when no password is found.
bool strip_url_password(const char *url, xstring &out)
{
   const char *sep = strstr(url, "://");
   if(!sep)
      return false;
   const char *a = sep + 3;
   const char *ae = a;
   while(*ae && *ae != '/')
      ae++;
   const char *at = 0;
   for(const char *p = a; p < ae; p++) {
      if(*p == '@')
         at = p;
   }
   if(!at)
      return false;
   const char *colon = static_cast<const char *>(memchr(a, ':', static_cast<size_t>(at - a)));
   if(!colon)
      return false;
   out.nset(url, static_cast<int>(colon - url));
   out.append(at);
   return true;
}

// Validates `url` (never echoing it in errors) and parses it into `u`.
ApiStatus validate_bookmark_url(const ApiPolicy &policy, const char *url, ParsedURL &u)
{
   if(!url || !*url)
      return invalid_url("url is empty");

   for(const char *p = url; *p; p++) {
      if(is_ctl(*p) || *p == ' ' || strchr(";|&`$<>\"'\\", *p))
         return invalid_url("url contains forbidden characters");
      if(p[0] == '%' && is_hex_digit(p[1]) && is_hex_digit(p[2])) {
         int v = hex_value(p[1]) * 16 + hex_value(p[2]);
         if(v < 0x20 || v == 0x7f)
            return invalid_url("url contains an encoded control character");
      }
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
   const char *path_text = u.path.get();
   if(path_text && u.path.length() != strlen(path_text))
      return invalid_url("url contains an embedded NUL");
   if(u.port) {
      const char *pt = u.port.get();
      if(!*pt || !all_digits(pt, strlen(pt)))
         return invalid_url("url port is not numeric");
   }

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
   if(!ApiPolicy::CheckHost(u.host.get()).ok())
      return invalid_url("url host is not allowed");
   return ApiStatus::Ok();
}

void redact_bookmark_url(const char *stored, xstring &out)
{
   out.set("");
   if(!stored || !*stored)
      return;
   bool well_formed = false;
   if(is_alpha_char(stored[0])) {
      const char *q = stored;
      while(is_scheme_body(*q))
         q++;
      well_formed = !strncmp(q, "://", 3);
   }
   bool doubtful = !strncasecmp(stored, "bm:", 3) || !strncasecmp(stored, "slot:", 5)
                || (!well_formed && strchr(stored, '@'));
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

// Only a file written by hand or by the command line has such a name. Every
// other one is given as it is.
void redact_bookmark_name(const char *name, xstring &out)
{
   if(strstr(name, "://") && strchr(name, '@'))
      redact_bookmark_url(name, out);
   else
      out.set(name);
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
   ApiStatus st = sync_bookmarks();
   if(!st.ok())
      return st;
   lftp_bookmarks.KeyValueDB::Rewind();
   for(const char *k = lftp_bookmarks.CurrentKey(); k; k = lftp_bookmarks.CurrentKey()) {
      ApiBookmarkEntry *e = new ApiBookmarkEntry;
      xstring name;
      redact_bookmark_name(k, name);
      e->name.set(name.get());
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
   if(too_long(name))
      return text_too_long("name");
   if(!out)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "output pointer is null", "out");
   ApiStatus st = sync_bookmarks();
   if(!st.ok())
      return st;
   const char *v = lftp_bookmarks.KeyValueDB::Lookup(name);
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
   if(too_long(name))
      return text_too_long("name");
   if(too_long(url))
      return text_too_long("url");
   ParsedURL u;
   ApiStatus st = validate_bookmark_url(policy, url, u);
   if(!st.ok())
      return st;

   xstring stored(url);
   if(u.pass && !save_password && !ResMgr::QueryBool("bmk:save-passwords", u.host)) {
      xstring stripped;
      if(!strip_url_password(url, stripped))
         return invalid_url("url credentials are not understood");
      ParsedURL u2;
      st = validate_bookmark_url(policy, stripped.get(), u2);
      if(!st.ok() || u2.pass)
         return invalid_url("url credentials are not understood");
      stored.set(stripped.get());
   }
   st = sync_bookmarks();
   if(!st.ok())
      return st;
   if(!lftp_bookmarks.KeyValueDB::Lookup(name) && lftp_bookmarks.Count() >= kMaxBookmarks)
      return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "too many bookmarks");
   return bookmark_change_status(lftp_bookmarks.Add(name, stored.get(), false));
}

ApiStatus BookmarkAliasCacheService::DeleteBookmark(const char *name)
{
   if(!valid_bookmark_name(name))
      return bad_name("name");
   ApiStatus st = sync_bookmarks();
   if(!st.ok())
      return st;
   if(!lftp_bookmarks.KeyValueDB::Lookup(name)) {
      if(too_long(name))
         return text_too_long("name");
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "bookmark not found", "name");
   }
   return bookmark_change_status(lftp_bookmarks.Remove(name, false));
}

ApiStatus BookmarkAliasCacheService::LookupValidatedBookmarkRawUrl(const char *name, xstring_c *raw_url_out) const
{
   if(!valid_bookmark_name(name))
      return bad_name("name");
   if(!raw_url_out)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "output pointer is null", "raw_url_out");
   if(too_long(name))
      return text_too_long("name");
   ApiStatus st = sync_bookmarks();
   if(!st.ok())
      return st;
   const char *v = lftp_bookmarks.KeyValueDB::Lookup(name);
   if(!v)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "bookmark not found", "name");
   ParsedURL u;
   st = validate_bookmark_url(policy, v, u);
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
   if(too_long(name))
      return text_too_long("name");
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
   if(too_long(name))
      return text_too_long("name");
   if(too_long(value))
      return text_too_long("value");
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
      if(name_in(name, kBuiltinCommandNames, COUNT_OF(kBuiltinCommandNames)))
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "alias name shadows a built-in command", "name");
      ApiStatus st = check_alias_host_exec(policy, value);
      if(!st.ok())
         return st;
   }
   if(!Alias::Find(name)) {
      int count = 0;
      for(const Alias *a = Alias::First(); a; a = a->Next())
         count++;
      if(count >= kMaxAliases)
         return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "too many aliases");
   }
   Alias::Add(name, value);
   return ApiStatus::Ok();
}

ApiStatus BookmarkAliasCacheService::DeleteAlias(const char *name)
{
   if(!valid_alias_name(name))
      return bad_name("name");
   if(!Alias::Find(name)) {
      if(too_long(name))
         return text_too_long("name");
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "alias not found", "name");
   }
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

   // The same guard as every other setting write (TimeIntervalValidate ignores trailing
   // text, so it lets a newline through). All items are checked before any is applied.
   for(int i = 0; i < 5; i++) {
      if(!changes[i].value)
         continue;
      ApiStatus st = policy.CheckSettingWrite(changes[i].name, 0, changes[i].value.get());
      if(!st.ok())
         return st;
   }

   const char *err = 0;
   int failed_idx = -1;
   for(int i = 0; i < 5 && !err; i++) {
      if(!changes[i].value)
         continue;
      changes[i].old_value.set(static_cast<const char *>(ResMgr::Query(changes[i].name, 0)));
      err = ResMgr::Set(changes[i].name, 0, changes[i].value.get());
      if(err)
         failed_idx = i;
   }
   if(err) {
      for(int i = 0; i < failed_idx; i++) {
         if(changes[i].value && changes[i].old_value)
            (void)ResMgr::Set(changes[i].name, 0, changes[i].old_value.get());
      }
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "invalid cache setting value", changes[failed_idx].name);
   }

   FileAccess::cache->Trim();
   return ApiStatus::Ok();
}

} // namespace lftp_api
