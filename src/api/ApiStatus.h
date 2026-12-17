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

#ifndef API_STATUS_H
#define API_STATUS_H

#include "lftp/api.h"
#include "xstring.h"

namespace lftp_api {

struct ApiStatus {
   lftp_api_err_t code;
   xstring_c message;
   xstring_c field;
   int sys_errno;

   ApiStatus();
   ApiStatus(const ApiStatus &other);
   ApiStatus &operator=(const ApiStatus &other);
   ~ApiStatus();

   bool ok() const { return code == LFTP_API_OK; }
   static ApiStatus Ok();
   static ApiStatus Error(lftp_api_err_t c, const char *msg, const char *fld = 0, int err_no = 0);
};

} // namespace lftp_api

#endif // API_STATUS_H
