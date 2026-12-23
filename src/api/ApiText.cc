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
#include <stdlib.h>
#include <string.h>
#include "api/ApiText.h"
#include "api/ApiPolicy.h"
#include "FileAccess.h"
#include "url.h"

namespace lftp_api {

namespace {

bool is_ctl(char c)
{
   unsigned char uc = static_cast<unsigned char>(c);
   return uc < 0x20 || uc == 0x7f;
}

bool is_scheme_body(char c)
{
   return api_is_alpha_char(c) || api_is_digit_char(c) || c == '+' || c == '-' || c == '.';
}

bool is_hex_digit(char c)
{
   return api_is_digit_char(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int hex_value(char c)
{
   if(api_is_digit_char(c))
      return c - '0';
   if(c >= 'a' && c <= 'f')
      return c - 'a' + 10;
   return c - 'A' + 10;
}

// True when "://" follows text[end], possibly after more scheme characters.
bool scheme_delimiter_follows(const char *text, size_t end)
{
   while(is_scheme_body(text[end]))
      end++;
   return !strncmp(text + end, "://", 3);
}

// True when text[pos, pos+len) lies wholly inside the scheme token of a "scheme://".
bool inside_scheme_token(const char *text, size_t pos, size_t len)
{
   for(size_t i = 0; i < len; i++) {
      if(!is_scheme_body(text[pos + i]))
         return false;
   }
   return scheme_delimiter_follows(text, pos + len);
}

bool has_url_delimiter(const char *s)
{
   return strpbrk(s, ":/@") != 0;
}

// Replaces every occurrence of secret in text (appending to out), except a match
// that is only part of a URL scheme. Sets *delimiter_hit when a secret that
// contains URL delimiters occurs at all, or any match is directly followed by
// "://": such a match may have hidden a URL.
void mask_secret(const char *text, const char *secret, xstring &out, bool *delimiter_hit)
{
   size_t secret_len = api_has(secret) ? strlen(secret) : 0;
   bool delim = secret_len > 0 && has_url_delimiter(secret);
   const char *base = api_nz(text);
   const char *s = base;
   while(*s) {
      if(secret_len > 0 && !strncmp(s, secret, secret_len)
      && !inside_scheme_token(base, s - base, secret_len)) {
         if(delimiter_hit && (delim || scheme_delimiter_follows(base, s - base + secret_len)))
            *delimiter_hit = true;
         out.append("***");
         s += secret_len;
      } else {
         out.append(*s++);
      }
   }
}

} // namespace

bool api_has(const char *s)
{
   return s && *s;
}

const char *api_nz(const char *s)
{
   return s ? s : "";
}

bool api_is_alpha_char(char c)
{
   return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool api_is_digit_char(char c)
{
   return c >= '0' && c <= '9';
}

bool api_text_is_safe(const char *s, bool check_percent)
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

ApiStatus api_bad_arg(const char *msg, const char *field)
{
   return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, msg, field);
}

ApiStatus api_unsafe_text(const char *field)
{
   return api_bad_arg("text contains control characters", field);
}

ApiSchemeProbe api_probe_scheme(const char *text)
{
   ApiSchemeProbe r = { 0, false, false, 0 };
   if(!api_is_alpha_char(text[0]))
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

void api_lower_into(const char *s, size_t n, xstring &out)
{
   out.set("");
   for(size_t i = 0; i < n; i++) {
      char c = s[i];
      out.append((c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c);
   }
}

bool api_is_pseudo_scheme(const char *lower_scheme)
{
   return !strcmp(lower_scheme, "bm") || !strcmp(lower_scheme, "slot");
}

// A cd target is a directory name. Text that names a URL (scheme://, or the
// file:, bm: and slot: forms) is refused by looking at it: url::is_url() builds a
// ParsedURL, which expands bookmarks and slots (a bookmark that names itself
// recurses without end). "a:b" is an ordinary relative directory.
bool api_looks_like_url(const char *text)
{
   ApiSchemeProbe sp = api_probe_scheme(text);
   if(!sp.colon)
      return false;
   if(sp.slashes)
      return true;
   xstring name;
   api_lower_into(text, sp.len, name);
   return api_is_pseudo_scheme(name.get()) || !strcmp(name.get(), "file");
}

// Server and library messages may echo the password, either inside a URL or as
// plain text. The password (encoded form first, then literal) goes first, on the
// original text, so that no fragment survives the URL scan. A password that
// contains URL delimiters can swallow the delimiters of a URL in the text and
// hide it from the scan: then the whole text is dropped (fail closed).
bool api_mask_password(const char *raw, const char *password, xstring &out)
{
   xstring step1;
   step1.set(api_nz(raw));
   bool delimiter_hit = false;
   if(api_has(password)) {
      xstring encoded;
      encoded.set(url::encode(password, URL_PASS_UNSAFE));
      if(encoded.length() > 0 && strcmp(encoded.get(), password) != 0) {
         xstring tmp;
         mask_secret(step1.get(), encoded.get(), tmp, &delimiter_hit);
         step1.set(tmp.get() ? tmp.get() : "");
      }
      xstring tmp;
      mask_secret(step1.get(), password, tmp, &delimiter_hit);
      step1.set(tmp.get() ? tmp.get() : "");
   }
   out.set(delimiter_hit ? "***" : api_nz(step1.get()));
   return !delimiter_hit;
}

void api_redact_error_text(const char *raw, const char *password, xstring_c &out)
{
   xstring masked;
   if(!api_mask_password(raw, password, masked)) {
      out.set("***");
      return;
   }
   xstring red;
   ApiPolicy::RedactEmbeddedUrls(api_nz(masked.get()), red);
   out.set(red.length() > 0 ? red.get() : "");
}

void api_redact_token(const char *text, xstring_c &out)
{
   // The URLs are masked in the encoded form, which has no space or control
   // character and comes back unchanged. Only this scan runs: one that stopped
   // at a space would cut a password in two and leave its end for this one not
   // to find.
   xstring enc;
   enc.set(url::encode(api_nz(text), URL_PATH_UNSAFE).get());
   xstring red;
   ApiPolicy::RedactEncodedToken(api_nz(enc.get()), red);
   out.set(url::decode(api_nz(red.get())));
}

void api_set_cut(xstring_c &out, const char *s, size_t max)
{
   size_t n = strlen(s);
   if(n > max) {
      // a character has at most three continuation bytes
      size_t back = 0;
      while(back < 3 && (static_cast<unsigned char>(s[max - back]) & 0xC0) == 0x80)
         back++;
      n = max - back;
   }
   out.nset(s, static_cast<int>(n));
}

lftp_api_err_t api_map_access_error(int res)
{
   return res == FileAccess::NO_FILE ? LFTP_API_ERR_NOT_FOUND : LFTP_API_ERR_REMOTE_PROTOCOL;
}

ApiStatus api_join_local(const char *base_dir, const char *path, const char *field, xstring &out)
{
   if(path[0] == '~' && (path[1] == 0 || path[1] == '/')) {
      const char *home = getenv("HOME");
      if(!home || home[0] != '/')
         return api_bad_arg("HOME is not usable for ~ expansion", field);
      out.set(home);
      out.append(path + 1);
   } else if(path[0] == '/') {
      out.set(path);
   } else {
      if(!base_dir || !*base_dir)
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "no confined local directory is available", field);
      out.set(base_dir);
      if(!out.ends_with("/"))
         out.append('/');
      out.append(path);
   }
   return ApiStatus::Ok();
}

} // namespace lftp_api
