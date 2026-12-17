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

#ifndef LFTP_API_H
#define LFTP_API_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum lftp_api_err {
   LFTP_API_OK = 0,
   LFTP_API_ERR_INVALID_ARGUMENT = 1,
   LFTP_API_ERR_UNAUTHORIZED = 2,
   LFTP_API_ERR_POLICY_DENIED = 3,
   LFTP_API_ERR_NOT_FOUND = 4,
   LFTP_API_ERR_CONFLICT = 5,
   LFTP_API_ERR_PAYLOAD_TOO_LARGE = 6,
   LFTP_API_ERR_RATE_LIMITED = 7,
   LFTP_API_ERR_REMOTE_PROTOCOL = 8,
   LFTP_API_ERR_TIMEOUT = 9,
   LFTP_API_ERR_INTERNAL = 10
} lftp_api_err_t;

typedef enum lftp_api_tier {
   LFTP_API_TIER_1_SAFE = 1,
   LFTP_API_TIER_2_SENSITIVE_FS_TLS = 2,
   LFTP_API_TIER_3_HOST_EXEC = 3
} lftp_api_tier_t;

int lftp_api_err_http_status(lftp_api_err_t err);
const char *lftp_api_err_name(lftp_api_err_t err);

#ifdef __cplusplus
}
#endif

#endif /* LFTP_API_H */
