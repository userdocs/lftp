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

#ifndef API_TEXT_H
#define API_TEXT_H

#include <stddef.h>
#include "lftp/api.h"
#include "api/ApiStatus.h"
#include "xstring.h"

namespace lftp_api {

// Text checks, error redaction and path joining shared by the API services.
// None of them looks at the network or at lftp's global state.

// Non-NULL, non-empty.
bool api_has(const char *s);
// s, or "" for NULL.
const char *api_nz(const char *s);

// No control characters; with check_percent also no percent-encoded ones
// (%00, %0d%0a, ...): CR/LF would inject FTP/HTTP commands.
bool api_text_is_safe(const char *s, bool check_percent);

// INVALID_ARGUMENT with the given message and field.
ApiStatus api_bad_arg(const char *msg, const char *field);
// INVALID_ARGUMENT "text contains control characters".
ApiStatus api_unsafe_text(const char *field);

// True for text that names a URL: scheme://, or the file:, bm: and slot:
// forms. Decided by looking at the text; no ParsedURL is built, because that
// expands bookmarks and slots. "a:b" is an ordinary relative name.
bool api_looks_like_url(const char *text);

// Server and library messages may echo the password, in a URL or as plain
// text. The password (encoded form first, then literal) is masked, then every
// URL in the text goes through ApiPolicy::RedactEmbeddedUrls. A password that
// contains URL delimiters can hide a URL from that scan: then the whole text
// becomes "***" (fail closed). Pass the session's password, or NULL.
void api_redact_error_text(const char *raw, const char *password, xstring_c &out);
// The first half of api_redact_error_text(): the password alone is masked. False,
// with out "***", when the text has to be dropped as a whole.
bool api_mask_password(const char *raw, const char *password, xstring &out);
// Masks the password of every URL in a text that is one token, such as a name:
// a space or control character in it does not end a URL.
void api_redact_token(const char *text, xstring_c &out);
// At most max bytes of s, without splitting a UTF-8 character.
void api_set_cut(xstring_c &out, const char *s, size_t max);

// NO_FILE is NOT_FOUND; every other FileAccess::status, NO_ACCESS (the server
// refused or failed, so nothing is known about the file) included, is
// REMOTE_PROTOCOL.
lftp_api_err_t api_map_access_error(int res);

// The part of local path confinement that comes before ApiPolicy::
// ValidateLocalPath: "~" and "~/..." through $HOME, an absolute path as it is,
// and a relative path joined to base_dir. Errors name `field`. Does not check
// the result, and does not look for control characters.
ApiStatus api_join_local(const char *base_dir, const char *path, const char *field, xstring &out);

// Pieces of the scheme parser that the session service shares with
// api_looks_like_url().
struct ApiSchemeProbe {
   size_t len;       // length of the leading "scheme" characters, 0 if none
   bool colon;       // followed by ':'
   bool slashes;     // followed by "://"
   char after_colon; // character after the ':' (0 when there is no colon)
};
ApiSchemeProbe api_probe_scheme(const char *text);
bool api_is_alpha_char(char c);
bool api_is_digit_char(char c);
// Replaces out with the lower-cased first n characters of s.
void api_lower_into(const char *s, size_t n, xstring &out);
// "bm" or "slot" (lower case): names that ParsedURL expands.
bool api_is_pseudo_scheme(const char *lower_scheme);

} // namespace lftp_api

#endif // API_TEXT_H
