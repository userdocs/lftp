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
#include "api/ApiStatus.h"

extern "C" {

int lftp_api_err_http_status(lftp_api_err_t err)
{
   switch(err) {
   case LFTP_API_OK:                    return 200;
   case LFTP_API_ERR_INVALID_ARGUMENT:  return 400;
   case LFTP_API_ERR_UNAUTHORIZED:      return 401;
   case LFTP_API_ERR_POLICY_DENIED:     return 403;
   case LFTP_API_ERR_NOT_FOUND:         return 404;
   case LFTP_API_ERR_CONFLICT:          return 409;
   case LFTP_API_ERR_PAYLOAD_TOO_LARGE: return 413;
   case LFTP_API_ERR_RATE_LIMITED:      return 429;
   case LFTP_API_ERR_REMOTE_PROTOCOL:   return 502;
   case LFTP_API_ERR_TIMEOUT:           return 504;
   case LFTP_API_ERR_INTERNAL:
   default:                             return 500;
   }
}

const char *lftp_api_err_name(lftp_api_err_t err)
{
   switch(err) {
   case LFTP_API_OK:                    return "OK";
   case LFTP_API_ERR_INVALID_ARGUMENT:  return "INVALID_ARGUMENT";
   case LFTP_API_ERR_UNAUTHORIZED:      return "UNAUTHORIZED";
   case LFTP_API_ERR_POLICY_DENIED:     return "POLICY_DENIED";
   case LFTP_API_ERR_NOT_FOUND:         return "NOT_FOUND";
   case LFTP_API_ERR_CONFLICT:          return "CONFLICT";
   case LFTP_API_ERR_PAYLOAD_TOO_LARGE: return "PAYLOAD_TOO_LARGE";
   case LFTP_API_ERR_RATE_LIMITED:      return "RATE_LIMITED";
   case LFTP_API_ERR_REMOTE_PROTOCOL:   return "REMOTE_PROTOCOL";
   case LFTP_API_ERR_TIMEOUT:           return "TIMEOUT";
   case LFTP_API_ERR_INTERNAL:          return "INTERNAL";
   default:                             return "UNKNOWN";
   }
}

} // extern "C"

namespace lftp_api {

ApiStatus::ApiStatus()
   : code(LFTP_API_OK),
     sys_errno(0)
{
}

ApiStatus::ApiStatus(const ApiStatus &other)
   : code(other.code),
     message(other.message.get()),
     field(other.field.get()),
     sys_errno(other.sys_errno)
{
}

ApiStatus &ApiStatus::operator=(const ApiStatus &other)
{
   if(this != &other) {
      code = other.code;
      message.set(other.message.get());
      field.set(other.field.get());
      sys_errno = other.sys_errno;
   }
   return *this;
}

ApiStatus::~ApiStatus()
{
}

ApiStatus ApiStatus::Ok()
{
   return ApiStatus();
}

ApiStatus ApiStatus::Error(lftp_api_err_t c, const char *msg, const char *fld, int err_no)
{
   ApiStatus st;
   st.code = c;
   st.message.set(msg);
   st.field.set(fld);
   st.sys_errno = err_no;
   return st;
}

} // namespace lftp_api
