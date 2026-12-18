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
#include <assert.h>
#include <string.h>
#include "lftp/api.h"

char *program_name;

static const lftp_api_setting_schema_t *find_schema_item(
   const lftp_api_setting_schema_t *items, size_t count, const char *name)
{
   for(size_t i = 0; i < count; i++) {
      if(items[i].name && !strcmp(items[i].name, name))
         return &items[i];
   }
   return 0;
}

static const lftp_api_setting_entry_t *find_entry_item(
   const lftp_api_setting_entry_t *items, size_t count,
   const char *name, const char *closure)
{
   for(size_t i = 0; i < count; i++) {
      if(!items[i].name || strcmp(items[i].name, name) != 0)
         continue;
      if(closure == 0 && items[i].closure == 0)
         return &items[i];
      if(closure != 0 && items[i].closure != 0 && !strcmp(items[i].closure, closure))
         return &items[i];
   }
   return 0;
}

static void test_null_guards_and_free_helpers()
{
   assert(lftp_api_err_http_status(LFTP_API_OK) == 200);
   assert(lftp_api_err_http_status(LFTP_API_ERR_POLICY_DENIED) == 403);
   assert(!strcmp(lftp_api_err_name(LFTP_API_OK), "OK"));
   assert(!strcmp(lftp_api_err_name(LFTP_API_ERR_POLICY_DENIED), "POLICY_DENIED"));

   assert(!strcmp(lftp_api_last_error_message(0), ""));
   assert(lftp_api_policy_allow_tls_trust_mutation(0, 1) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_policy_allow_host_exec(0, 1) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_policy_clear_allowed_local_dirs(0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_policy_add_allowed_local_dir(0, "/tmp") == LFTP_API_ERR_INVALID_ARGUMENT);
   lftp_api_ctx_seal(0);
   lftp_api_ctx_destroy(0);
   assert(lftp_api_ctx_step(0) < 0);

   lftp_api_system_info_t info;
   assert(lftp_api_system_get_info(0, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_system_set_debug_level(0, 1) == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_setting_entry_t *entry = 0;
   assert(lftp_api_settings_get(0, "net:timeout", 0, &entry) == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_setting_entry_t *entries = 0;
   size_t count = 0;
   assert(lftp_api_settings_list(0, 0, &entries, &count) == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_setting_schema_t *schemas = 0;
   assert(lftp_api_settings_list_schema(0, &schemas, &count) == LFTP_API_ERR_INVALID_ARGUMENT);

   assert(lftp_api_settings_set(0, "net:timeout", 0, "10s") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_settings_unset(0, "net:timeout", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_settings_apply_batch(0, 0, 0) == LFTP_API_ERR_INVALID_ARGUMENT);

   // Free helpers must be safe on null / zero-count inputs
   lftp_api_setting_entry_free(0);
   lftp_api_setting_entry_array_free(0, 0);
   lftp_api_setting_schema_array_free(0, 0);

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   assert(!strcmp(lftp_api_last_error_message(ctx), ""));
   assert(lftp_api_system_get_info(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(lftp_api_settings_get(ctx, "net:timeout", 0, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_settings_list(ctx, 0, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_settings_list(ctx, 0, &entries, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_settings_list_schema(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_settings_list_schema(ctx, &schemas, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_policy_add_allowed_local_dir(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_policy_add_allowed_local_dir(ctx, "/nonexistent/lftp-api-c-abi-dir") == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_ctx_destroy(ctx);
}

static void test_policy_system_and_crud()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);

   // Pre-seal configuration works; post-seal policy mutation is denied
   assert(lftp_api_policy_allow_tls_trust_mutation(ctx, 0) == LFTP_API_OK);
   assert(lftp_api_policy_allow_host_exec(ctx, 0) == LFTP_API_OK);
   assert(lftp_api_policy_clear_allowed_local_dirs(ctx) == LFTP_API_OK);
   assert(lftp_api_policy_add_allowed_local_dir(ctx, "/tmp") == LFTP_API_OK);

   lftp_api_system_info_t pre_info;
   assert(lftp_api_system_get_info(ctx, &pre_info) == LFTP_API_OK);
   assert(pre_info.policy_sealed == 0);
   assert(pre_info.allow_tls_trust_mutation == 0);
   assert(pre_info.allow_host_exec == 0);
   assert(pre_info.debug_level == 0);

   lftp_api_ctx_seal(ctx);
   assert(lftp_api_policy_allow_host_exec(ctx, 1) == LFTP_API_ERR_POLICY_DENIED);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(lftp_api_policy_allow_tls_trust_mutation(ctx, 1) == LFTP_API_ERR_POLICY_DENIED);
   assert(lftp_api_policy_clear_allowed_local_dirs(ctx) == LFTP_API_ERR_POLICY_DENIED);
   assert(lftp_api_policy_add_allowed_local_dir(ctx, "/tmp") == LFTP_API_ERR_POLICY_DENIED);

   // System info & debug level (0..10 valid, outside rejected)
   assert(lftp_api_system_set_debug_level(ctx, 3) == LFTP_API_OK);
   assert(!strcmp(lftp_api_last_error_message(ctx), ""));
   assert(lftp_api_system_set_debug_level(ctx, -1) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(lftp_api_system_set_debug_level(ctx, 11) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_system_set_debug_level(ctx, 99) == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_system_info_t info;
   assert(lftp_api_system_get_info(ctx, &info) == LFTP_API_OK);
   assert(info.version != 0 && strlen(info.version) > 0);
   assert(info.with_modules == 0 || info.with_modules == 1);
   assert(info.with_ssl == 0 || info.with_ssl == 1);
   assert(info.policy_sealed == 1);
   assert(info.allow_tls_trust_mutation == 0);
   assert(info.allow_host_exec == 0);
   assert(info.active_sm_tasks >= 0);
   assert(info.active_jobs == 0);
   assert(info.debug_level == 3);

   // Verify debug level sets log:enabled/debug and log:level/debug, and 0 disables it
   lftp_api_setting_entry_t *dbg_enabled = 0;
   assert(lftp_api_settings_get(ctx, "log:enabled", "debug", &dbg_enabled) == LFTP_API_OK);
   assert(dbg_enabled != 0 && !strcmp(dbg_enabled->effective_value, "yes"));
   lftp_api_setting_entry_free(dbg_enabled);

   lftp_api_setting_entry_t *dbg_level = 0;
   assert(lftp_api_settings_get(ctx, "log:level", "debug", &dbg_level) == LFTP_API_OK);
   assert(dbg_level != 0 && !strcmp(dbg_level->effective_value, "3"));
   lftp_api_setting_entry_free(dbg_level);

   assert(lftp_api_system_set_debug_level(ctx, 0) == LFTP_API_OK);
   assert(lftp_api_system_get_info(ctx, &info) == LFTP_API_OK);
   assert(info.debug_level == 0);
   assert(lftp_api_settings_get(ctx, "log:enabled", "debug", &dbg_enabled) == LFTP_API_OK);
   assert(dbg_enabled != 0 && !strcmp(dbg_enabled->effective_value, "no"));
   lftp_api_setting_entry_free(dbg_enabled);
   assert(lftp_api_settings_unset(ctx, "log:enabled", "debug") == LFTP_API_OK);
   assert(lftp_api_settings_unset(ctx, "log:level", "debug") == LFTP_API_OK);

   // Cooperative event-loop step
   assert(lftp_api_ctx_step(ctx) >= 0);

   // Schema & Settings CRUD through C ABI (verifying standalone lifetime and zero ASan leaks)
   lftp_api_setting_schema_t *schemas = 0;
   size_t schema_count = 0;
   assert(lftp_api_settings_list_schema(ctx, &schemas, &schema_count) == LFTP_API_OK);
   assert(schema_count > 50);
   const lftp_api_setting_schema_t *timeout_schema =
      find_schema_item(schemas, schema_count, "net:timeout");
   assert(timeout_schema != 0);
   assert(!strcmp(timeout_schema->value_type, "time_interval"));
   assert(timeout_schema->tier == LFTP_API_TIER_1_SAFE);
   assert(timeout_schema->writable == 1);
   assert(timeout_schema->accepts_closure == 1);
   assert(timeout_schema->requires_closure == 0);
   lftp_api_setting_schema_array_free(schemas, schema_count);

   assert(lftp_api_settings_set(ctx, "net:timeout", "api.example.com", "45s") == LFTP_API_OK);
   lftp_api_setting_entry_t *entry = 0;
   assert(lftp_api_settings_get(ctx, "net:timeout", "api.example.com", &entry) == LFTP_API_OK);
   assert(entry != 0);
   assert(!strcmp(entry->name, "net:timeout"));
   assert(entry->closure != 0 && !strcmp(entry->closure, "api.example.com"));
   assert(!strcmp(entry->effective_value, "45s"));
   assert(entry->is_overridden == 1);
   assert(entry->writable == 1);

   // Returned C entry must remain valid even after mutating/unsetting ResMgr state
   assert(lftp_api_settings_set(ctx, "net:timeout", "api.example.com", "60s") == LFTP_API_OK);
   assert(!strcmp(entry->effective_value, "45s"));
   lftp_api_setting_entry_free(entry);

   lftp_api_setting_entry_t *overrides = 0;
   size_t override_count = 0;
   assert(lftp_api_settings_list(ctx, 0, &overrides, &override_count) == LFTP_API_OK);
   assert(override_count >= 1);
   const lftp_api_setting_entry_t *ov_item =
      find_entry_item(overrides, override_count, "net:timeout", "api.example.com");
   assert(ov_item != 0 && !strcmp(ov_item->effective_value, "60s"));
   lftp_api_setting_entry_array_free(overrides, override_count);

   lftp_api_setting_entry_t *all_settings = 0;
   size_t all_count = 0;
   assert(lftp_api_settings_list(ctx, 1, &all_settings, &all_count) == LFTP_API_OK);
   assert(all_count > 50);
   lftp_api_setting_entry_array_free(all_settings, all_count);

   assert(lftp_api_settings_unset(ctx, "net:timeout", "api.example.com") == LFTP_API_OK);

   // After unset, net:timeout/api.example.com is no longer in overrides, and non-overridden defaults are omitted
   assert(lftp_api_settings_list(ctx, 0, &overrides, &override_count) == LFTP_API_OK);
   assert(find_entry_item(overrides, override_count, "net:timeout", "api.example.com") == 0);
   assert(find_entry_item(overrides, override_count, "ftp:anon-user", 0) == 0);
   lftp_api_setting_entry_array_free(overrides, override_count);

   // Policy denials &confined directory checks through C ABI
   assert(lftp_api_settings_set(ctx, "sftp:connect-program", 0, "/bin/sh") == LFTP_API_ERR_POLICY_DENIED);
   assert(lftp_api_settings_set(ctx, "xfer:destination-directory", 0, "/tmp") == LFTP_API_OK);
   assert(lftp_api_settings_set(ctx, "xfer:destination-directory", 0, "/etc") == LFTP_API_ERR_POLICY_DENIED);
   assert(lftp_api_settings_unset(ctx, "xfer:destination-directory", 0) == LFTP_API_OK);

   // Batch apply and atomic rollback through C ABI
   assert(lftp_api_settings_apply_batch(ctx, 0, 0) == LFTP_API_OK);
   assert(lftp_api_settings_apply_batch(ctx, 0, 2) == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_setting_mutation_t ok_batch[2];
   ok_batch[0].name = "net:max-retries";
   ok_batch[0].closure = 0;
   ok_batch[0].value = "15";
   ok_batch[0].unset = 0;
   ok_batch[1].name = "http:authorization";
   ok_batch[1].closure = 0;
   ok_batch[1].value = "Bearer top-secret";
   ok_batch[1].unset = 0;
   assert(lftp_api_settings_apply_batch(ctx, ok_batch, 2) == LFTP_API_OK);

   // Secret value must be redacted as "***" over C ABI
   assert(lftp_api_settings_get(ctx, "http:authorization", 0, &entry) == LFTP_API_OK);
   assert(!strcmp(entry->effective_value, "***"));
   lftp_api_setting_entry_free(entry);

   // Failing batch rolls back prior item
   lftp_api_setting_mutation_t bad_batch[2];
   bad_batch[0].name = "net:max-retries";
   bad_batch[0].closure = 0;
   bad_batch[0].value = "99";
   bad_batch[0].unset = 0;
   bad_batch[1].name = "net:timeout";
   bad_batch[1].closure = 0;
   bad_batch[1].value = "invalid-interval";
   bad_batch[1].unset = 0;
   assert(lftp_api_settings_apply_batch(ctx, bad_batch, 2) == LFTP_API_ERR_INVALID_ARGUMENT);

   assert(lftp_api_settings_get(ctx, "net:max-retries", 0, &entry) == LFTP_API_OK);
   assert(!strcmp(entry->effective_value, "15"));
   lftp_api_setting_entry_free(entry);

   // Batch unset cleanup
   lftp_api_setting_mutation_t clean_batch[2];
   clean_batch[0].name = "net:max-retries";
   clean_batch[0].closure = 0;
   clean_batch[0].value = 0;
   clean_batch[0].unset = 1;
   clean_batch[1].name = "http:authorization";
   clean_batch[1].closure = 0;
   clean_batch[1].value = 0;
   clean_batch[1].unset = 1;
   assert(lftp_api_settings_apply_batch(ctx, clean_batch, 2) == LFTP_API_OK);

   lftp_api_ctx_destroy(ctx);
}

static void test_auto_seal_on_operational_calls()
{
   // 1. settings_set auto-seals unsealed context
   {
      lftp_api_ctx_t *ctx = lftp_api_ctx_create();
      assert(ctx != 0);
      assert(lftp_api_settings_set(ctx, "net:max-retries", 0, "5") == LFTP_API_OK);
      lftp_api_system_info_t info;
      assert(lftp_api_system_get_info(ctx, &info) == LFTP_API_OK);
      assert(info.policy_sealed == 1);
      assert(lftp_api_policy_allow_tls_trust_mutation(ctx, 1) == LFTP_API_ERR_POLICY_DENIED);
      assert(lftp_api_settings_unset(ctx, "net:max-retries", 0) == LFTP_API_OK);
      lftp_api_ctx_destroy(ctx);
   }

   // 2. settings_unset auto-seals unsealed context
   {
      lftp_api_ctx_t *ctx = lftp_api_ctx_create();
      assert(ctx != 0);
      assert(lftp_api_settings_unset(ctx, "net:max-retries", 0) == LFTP_API_OK);
      assert(lftp_api_policy_allow_host_exec(ctx, 1) == LFTP_API_ERR_POLICY_DENIED);
      lftp_api_ctx_destroy(ctx);
   }

   // 3. settings_apply_batch auto-seals unsealed context
   {
      lftp_api_ctx_t *ctx = lftp_api_ctx_create();
      assert(ctx != 0);
      assert(lftp_api_settings_apply_batch(ctx, 0, 0) == LFTP_API_OK);
      assert(lftp_api_policy_clear_allowed_local_dirs(ctx) == LFTP_API_ERR_POLICY_DENIED);
      lftp_api_ctx_destroy(ctx);
   }

   // 4. system_set_debug_level auto-seals unsealed context
   {
      lftp_api_ctx_t *ctx = lftp_api_ctx_create();
      assert(ctx != 0);
      assert(lftp_api_system_set_debug_level(ctx, 0) == LFTP_API_OK);
      assert(lftp_api_policy_add_allowed_local_dir(ctx, "/tmp") == LFTP_API_ERR_POLICY_DENIED);
      assert(lftp_api_settings_unset(ctx, "log:enabled", "debug") == LFTP_API_OK);
      lftp_api_ctx_destroy(ctx);
   }
}

int main(int argc, char **argv)
{
   static char fallback_prog[] = "api-c-abi";
   program_name = argc > 0 ? argv[0] : fallback_prog;

   test_null_guards_and_free_helpers();
   test_policy_system_and_crud();
   test_auto_seal_on_operational_calls();
   return 0;
}
