/*
 * lftp - file transfer program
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

/* Built by tests/cmake-consumer against an installed lftp package. It uses
 * the public C API as tests/api-c-abi.cc does: create a context, open a session
 * (nothing is contacted: verify is off), read it back, close it and free
 * everything. Every call's result is checked. Swapping the order of the
 * static archives does not make this program fail (tried in Milestone 2b,
 * Task 5), so it does not prove the archive order. */

#include <stdio.h>
#include <string.h>
#include "lftp/api.h"

/* The lftp libraries expect the program to define this, as lftp.cc does. */
char *program_name;

static int fail(lftp_api_ctx_t *ctx, const char *what, lftp_api_err_t err)
{
   fprintf(stderr, "consumer: %s failed: %s (%s)\n", what, lftp_api_err_name(err),
           ctx ? lftp_api_last_error_message(ctx) : "no context");
   return 1;
}

int main(int argc, char **argv)
{
   static char fallback_prog[] = "consumer";
   lftp_api_ctx_t *ctx;
   lftp_api_session_open_params_t params;
   lftp_api_session_info_t *info = 0;
   lftp_api_session_info_t *again = 0;
   lftp_api_err_t err;
   int rc = 0;

   program_name = argc > 0 ? argv[0] : fallback_prog;
   ctx = lftp_api_ctx_create();
   if(!ctx) {
      fprintf(stderr, "consumer: lftp_api_ctx_create failed\n");
      return 1;
   }

   /* An ftp session to a local address: with verify off nothing is contacted. */
   memset(&params, 0, sizeof(params));
   params.url_or_host = "127.0.0.1";
   params.proto = "ftp";
   params.port = "2121";
   params.user = "alice";
   params.password = "";
   err = lftp_api_session_open(ctx, &params, &info);
   if(err != LFTP_API_OK)
      rc = fail(ctx, "lftp_api_session_open", err);
   else if(!info || !info->session_id || strcmp(info->proto, "ftp")
           || strcmp(info->host, "127.0.0.1") || info->state != LFTP_API_SESSION_READY) {
      fprintf(stderr, "consumer: lftp_api_session_open returned an unexpected session\n");
      rc = 1;
   } else {
      err = lftp_api_session_get(ctx, info->session_id, &again);
      if(err != LFTP_API_OK)
         rc = fail(ctx, "lftp_api_session_get", err);
      else if(!again || strcmp(again->session_id, info->session_id)) {
         fprintf(stderr, "consumer: lftp_api_session_get returned another session\n");
         rc = 1;
      }
      lftp_api_session_info_free(again);
      err = lftp_api_session_close(ctx, info->session_id, 1);
      if(err != LFTP_API_OK)
         rc = fail(ctx, "lftp_api_session_close", err);
   }
   lftp_api_session_info_free(info);

   lftp_api_ctx_destroy(ctx);
   return rc;
}
