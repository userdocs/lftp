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

#include <stddef.h>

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

typedef enum lftp_api_session_state {
   LFTP_API_SESSION_READY = 0,
   LFTP_API_SESSION_VERIFYING = 1,
   LFTP_API_SESSION_ERROR = 2
} lftp_api_session_state_t;

int lftp_api_err_http_status(lftp_api_err_t err);
const char *lftp_api_err_name(lftp_api_err_t err);

typedef struct lftp_api_ctx lftp_api_ctx_t;

typedef struct lftp_api_setting_schema {
   const char *name;
   const char *default_value;
   const char *value_type;
   lftp_api_tier_t tier;
   int writable;
   int accepts_closure;
   int requires_closure;
} lftp_api_setting_schema_t;

typedef struct lftp_api_setting_entry {
   const char *name;
   const char *closure;
   const char *effective_value;
   const char *default_value;
   lftp_api_tier_t tier;
   int is_overridden;
   int writable;
} lftp_api_setting_entry_t;

typedef struct lftp_api_setting_mutation {
   const char *name;
   const char *closure;
   const char *value;
   int unset;
} lftp_api_setting_mutation_t;

typedef struct lftp_api_system_info {
   const char *version;
   int with_modules;
   int with_ssl;
   int policy_sealed;
   int allow_tls_trust_mutation;
   int allow_host_exec;
   int active_sm_tasks;
   int active_jobs;
   int debug_level;
} lftp_api_system_info_t;

lftp_api_ctx_t *lftp_api_ctx_create(void);
void lftp_api_ctx_destroy(lftp_api_ctx_t *ctx);
const char *lftp_api_last_error_message(const lftp_api_ctx_t *ctx);

/* Policy configuration (must be called before lftp_api_ctx_seal) */
lftp_api_err_t lftp_api_policy_allow_tls_trust_mutation(lftp_api_ctx_t *ctx, int allow);
lftp_api_err_t lftp_api_policy_allow_host_exec(lftp_api_ctx_t *ctx, int allow);
lftp_api_err_t lftp_api_policy_clear_allowed_local_dirs(lftp_api_ctx_t *ctx);
lftp_api_err_t lftp_api_policy_add_allowed_local_dir(lftp_api_ctx_t *ctx, const char *dir_path);
void lftp_api_ctx_seal(lftp_api_ctx_t *ctx);

/* Non-blocking cooperative SMTask stepping */
int lftp_api_ctx_step(lftp_api_ctx_t *ctx);

/* System & diagnostics (ver, capabilities, tasks, debug level) */
lftp_api_err_t lftp_api_system_get_info(lftp_api_ctx_t *ctx, lftp_api_system_info_t *out_info);
lftp_api_err_t lftp_api_system_set_debug_level(lftp_api_ctx_t *ctx, int level);

/* Settings API */
lftp_api_err_t lftp_api_settings_get(
   lftp_api_ctx_t *ctx, const char *name, const char *closure,
   lftp_api_setting_entry_t **out_entry);
void lftp_api_setting_entry_free(lftp_api_setting_entry_t *entry);

lftp_api_err_t lftp_api_settings_list(
   lftp_api_ctx_t *ctx, int include_defaults,
   lftp_api_setting_entry_t **out_items, size_t *out_count);
void lftp_api_setting_entry_array_free(lftp_api_setting_entry_t *items, size_t count);

lftp_api_err_t lftp_api_settings_list_schema(
   lftp_api_ctx_t *ctx,
   lftp_api_setting_schema_t **out_items, size_t *out_count);
void lftp_api_setting_schema_array_free(lftp_api_setting_schema_t *items, size_t count);

lftp_api_err_t lftp_api_settings_set(
   lftp_api_ctx_t *ctx, const char *name, const char *closure, const char *value);
lftp_api_err_t lftp_api_settings_unset(
   lftp_api_ctx_t *ctx, const char *name, const char *closure);
lftp_api_err_t lftp_api_settings_apply_batch(
   lftp_api_ctx_t *ctx, const lftp_api_setting_mutation_t *items, size_t count);

#ifdef __cplusplus
}
#endif

#endif /* LFTP_API_H */
