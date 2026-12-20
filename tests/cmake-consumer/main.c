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

/* Built by tests/cmake-consumer against an installed lftp package: create an
 * API context, seal it and free it, as tests/api-c-abi.cc does. */

#include <stdio.h>
#include "lftp/api.h"

/* The lftp libraries expect the program to define this, as lftp.cc does. */
char *program_name;

int main(int argc, char **argv)
{
   static char fallback_prog[] = "consumer";
   lftp_api_ctx_t *ctx;

   program_name = argc > 0 ? argv[0] : fallback_prog;
   ctx = lftp_api_ctx_create();
   if(!ctx) {
      fprintf(stderr, "consumer: lftp_api_ctx_create failed\n");
      return 1;
   }
   lftp_api_ctx_seal(ctx);
   lftp_api_ctx_destroy(ctx);
   return 0;
}
