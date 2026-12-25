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

#ifndef API_BOOKMARK_ALIAS_CACHE_SERVICE_H
#define API_BOOKMARK_ALIAS_CACHE_SERVICE_H

#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/ApiStatus.h"
#include "xarray.h"
#include "xstring.h"

namespace lftp_api {

// Limits of the process-wide stores; what holds more can be read and shortened.
const int kMaxBookmarks = 1000;
const int kMaxAliases = 1000;          // those of the command line count too
const size_t kMaxStoreTextBytes = 4096; // every name, url and alias value

struct ApiBookmarkEntry {
   xstring_c name;
   xstring_c url;             // redacted via ApiPolicy
};

struct ApiAliasEntry {
   xstring_c name;
   xstring_c value;           // redacted (fails closed to "***")
};

struct ApiCacheStatus {
   bool enabled;
   long bytes_used;
   int entry_count;
   long max_bytes;
   xstring_c expire;
   xstring_c expire_negative;
   bool cache_empty_listings;
   ApiCacheStatus()
      : enabled(false),
        bytes_used(0),
        entry_count(0),
        max_bytes(0),
        cache_empty_listings(false) {}
};

class BookmarkAliasCacheService {
   const ApiPolicy &policy;

   BookmarkAliasCacheService(const BookmarkAliasCacheService &);
   BookmarkAliasCacheService &operator=(const BookmarkAliasCacheService &);

public:
   explicit BookmarkAliasCacheService(const ApiPolicy &pol);
   ~BookmarkAliasCacheService();

   ApiStatus ListBookmarks(xarray_p<ApiBookmarkEntry> &out) const;
   ApiStatus GetBookmark(const char *name, ApiBookmarkEntry *out) const;
   ApiStatus SetBookmark(const char *name, const char *url, bool save_password = false);
   ApiStatus DeleteBookmark(const char *name);
   // Returns the stored (unredacted) URL after full validation. Intended for
   // trusted in-process callers such as SessionSlotService.
   ApiStatus LookupValidatedBookmarkRawUrl(const char *name, xstring_c *raw_url_out) const;

   ApiStatus ListAliases(xarray_p<ApiAliasEntry> &out) const;
   ApiStatus GetAlias(const char *name, ApiAliasEntry *out) const;
   ApiStatus SetAlias(const char *name, const char *value);
   ApiStatus DeleteAlias(const char *name);

   ApiStatus GetCacheStatus(ApiCacheStatus *out) const;
   ApiStatus FlushCache();
   // enable_tri / cache_empty_tri: -1 unchanged, 0 off, 1 on.
   // max_bytes: -1 unchanged. expire / expire_negative: NULL unchanged.
   ApiStatus ConfigureCache(int enable_tri, long max_bytes, const char *expire,
                            const char *expire_negative, int cache_empty_tri = -1);
};

} // namespace lftp_api

#endif // API_BOOKMARK_ALIAS_CACHE_SERVICE_H
