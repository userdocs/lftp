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
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "lftp/api.h"
#include "private-home.h"

char *program_name;

static char self_path[4096];   // this program, for a test that runs it again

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
   assert(lftp_api_policy_allow_login_routing(0, 1) == LFTP_API_ERR_INVALID_ARGUMENT);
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

static void make_sandbox(char *root_out, size_t size);
static void copy_text(char *dst, size_t size, const char *src);

static void test_policy_system_and_crud()
{
   // a folder of its own: /tmp itself may be above the home directory
   char local_dir[PATH_MAX];
   make_sandbox(local_dir, sizeof(local_dir));
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);

   // Pre-seal configuration works; post-seal policy mutation is denied
   assert(lftp_api_policy_allow_tls_trust_mutation(ctx, 1) == LFTP_API_OK);   // the debug log
   assert(lftp_api_policy_allow_host_exec(ctx, 0) == LFTP_API_OK);
   assert(lftp_api_policy_allow_login_routing(ctx, 0) == LFTP_API_OK);
   assert(lftp_api_policy_clear_allowed_local_dirs(ctx) == LFTP_API_OK);
   assert(lftp_api_policy_add_allowed_local_dir(ctx, local_dir) == LFTP_API_OK);

   lftp_api_system_info_t pre_info;
   assert(lftp_api_system_get_info(ctx, &pre_info) == LFTP_API_OK);
   assert(pre_info.policy_sealed == 0);
   assert(pre_info.allow_tls_trust_mutation == 1);
   assert(pre_info.allow_host_exec == 0);
   assert(pre_info.debug_level == 0);

   lftp_api_ctx_seal(ctx);
   assert(lftp_api_policy_allow_host_exec(ctx, 1) == LFTP_API_ERR_POLICY_DENIED);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(lftp_api_policy_allow_tls_trust_mutation(ctx, 1) == LFTP_API_ERR_POLICY_DENIED);
   assert(lftp_api_policy_allow_login_routing(ctx, 1) == LFTP_API_ERR_POLICY_DENIED);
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
   assert(info.allow_tls_trust_mutation == 1);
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
   assert(lftp_api_settings_set(ctx, "dns:name", "api.example.com", "127.0.0.1") == LFTP_API_ERR_POLICY_DENIED);

   // Cooperative event-loop step: lftp's own task is always counted
   assert(lftp_api_ctx_step(ctx) > 0);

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
   assert(lftp_api_settings_set(ctx, "xfer:destination-directory", 0, local_dir) == LFTP_API_OK);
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
   assert(lftp_api_settings_apply_batch(ctx, ok_batch, 2) == LFTP_API_ERR_INVALID_ARGUMENT);
   ok_batch[1].closure = "api.example.com";
   ok_batch[1].value = "Bearer top-secret";
   ok_batch[1].unset = 0;
   assert(lftp_api_settings_apply_batch(ctx, ok_batch, 2) == LFTP_API_OK);

   // Secret value must be redacted as "***" over C ABI
   assert(lftp_api_settings_get(ctx, "http:authorization", "api.example.com", &entry) == LFTP_API_OK);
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
   clean_batch[1].closure = "api.example.com";
   clean_batch[1].value = 0;
   clean_batch[1].unset = 1;
   assert(lftp_api_settings_apply_batch(ctx, clean_batch, 2) == LFTP_API_OK);

   lftp_api_ctx_destroy(ctx);
   assert(rmdir(local_dir) == 0);
}

// The debug level writes log:enabled and log:level: it needs what they need.
static void test_debug_level_needs_the_trust_switch()
{
   // 0: no switch, 1: login routing, 2: host exec, 3: TLS trust
   for(int sw = 0; sw < 4; sw++) {
      lftp_api_ctx_t *ctx = lftp_api_ctx_create();
      assert(ctx != 0);
      if(sw == 1)
         assert(lftp_api_policy_allow_login_routing(ctx, 1) == LFTP_API_OK);
      if(sw == 2)
         assert(lftp_api_policy_allow_host_exec(ctx, 1) == LFTP_API_OK);
      if(sw == 3)
         assert(lftp_api_policy_allow_tls_trust_mutation(ctx, 1) == LFTP_API_OK);

      lftp_api_setting_entry_t *enabled = 0, *level = 0;
      assert(lftp_api_settings_get(ctx, "log:enabled", "debug", &enabled) == LFTP_API_OK);
      assert(lftp_api_settings_get(ctx, "log:level", "debug", &level) == LFTP_API_OK);

      const lftp_api_err_t want = sw == 3 ? LFTP_API_OK : LFTP_API_ERR_POLICY_DENIED;
      for(int n = 5; n >= 0; n -= 5) {
         assert(lftp_api_system_set_debug_level(ctx, n) == want);
         if(sw == 3)
            continue;
         // the answer of the setting itself
         char said[256];
         copy_text(said, sizeof(said), lftp_api_last_error_message(ctx));
         assert(lftp_api_settings_set(ctx, "log:enabled", "debug", n ? "yes" : "no") == want);
         assert(!strcmp(said, lftp_api_last_error_message(ctx)));
         assert(strstr(said, "log:enabled") && strstr(said, "api:allow-tls-trust-mutation"));
      }
      // the range is looked at first
      assert(lftp_api_system_set_debug_level(ctx, 11) == LFTP_API_ERR_INVALID_ARGUMENT);

      lftp_api_system_info_t info;
      assert(lftp_api_system_get_info(ctx, &info) == LFTP_API_OK);
      assert(info.policy_sealed == 1 && info.debug_level == 0);
      if(sw != 3) {
         // nothing was changed
         lftp_api_setting_entry_t *after = 0;
         assert(lftp_api_settings_get(ctx, "log:enabled", "debug", &after) == LFTP_API_OK);
         assert(after->is_overridden == enabled->is_overridden);
         assert(!strcmp(after->effective_value, enabled->effective_value));
         lftp_api_setting_entry_free(after);
         assert(lftp_api_settings_get(ctx, "log:level", "debug", &after) == LFTP_API_OK);
         assert(after->is_overridden == level->is_overridden);
         assert(!strcmp(after->effective_value, level->effective_value));
         lftp_api_setting_entry_free(after);
      } else {
         assert(lftp_api_system_set_debug_level(ctx, 5) == LFTP_API_OK);
         assert(lftp_api_system_get_info(ctx, &info) == LFTP_API_OK);
         assert(info.debug_level == 5);
         assert(lftp_api_system_set_debug_level(ctx, 0) == LFTP_API_OK);
         assert(lftp_api_settings_unset(ctx, "log:enabled", "debug") == LFTP_API_OK);
         assert(lftp_api_settings_unset(ctx, "log:level", "debug") == LFTP_API_OK);
      }
      lftp_api_setting_entry_free(enabled);
      lftp_api_setting_entry_free(level);
      lftp_api_ctx_destroy(ctx);
   }
}

// api:allow-login-routing: off by default, set before sealing.
static void test_login_routing_switch()
{
   for(int allow = 0; allow < 2; allow++) {
      lftp_api_ctx_t *ctx = lftp_api_ctx_create();
      assert(ctx != 0);
      if(allow)
         assert(lftp_api_policy_allow_login_routing(ctx, 1) == LFTP_API_OK);
      const lftp_api_err_t routed = allow ? LFTP_API_OK : LFTP_API_ERR_POLICY_DENIED;
      const lftp_api_err_t login = allow ? LFTP_API_OK : LFTP_API_ERR_INVALID_ARGUMENT;
      assert(lftp_api_settings_set(ctx, "dns:name", "api.example.com", "127.0.0.1") == routed);
      assert(lftp_api_settings_unset(ctx, "dns:name", "api.example.com") == routed);
      assert(lftp_api_settings_set(ctx, "ftp:acct", 0, "account") == login);
      assert(lftp_api_settings_unset(ctx, "ftp:acct", 0) == login);

      lftp_api_setting_schema_t *schemas = 0;
      size_t count = 0;
      assert(lftp_api_settings_list_schema(ctx, &schemas, &count) == LFTP_API_OK);
      const lftp_api_setting_schema_t *acct = find_schema_item(schemas, count, "ftp:acct");
      assert(acct != 0 && acct->writable && acct->requires_closure == !allow);
      lftp_api_setting_schema_array_free(schemas, count);
      lftp_api_ctx_destroy(ctx);
   }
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
      assert(lftp_api_policy_allow_tls_trust_mutation(ctx, 1) == LFTP_API_OK);
      assert(lftp_api_system_set_debug_level(ctx, 0) == LFTP_API_OK);
      assert(lftp_api_policy_add_allowed_local_dir(ctx, "/tmp") == LFTP_API_ERR_POLICY_DENIED);
      assert(lftp_api_policy_allow_login_routing(ctx, 1) == LFTP_API_ERR_POLICY_DENIED);
      lftp_api_ctx_destroy(ctx);
   }
}

// ---------------------------------------------------------------------------
// Milestone 2: protocol policy, sessions, slots and the connection cache
// ---------------------------------------------------------------------------

static int is_sealed(lftp_api_ctx_t *ctx)
{
   lftp_api_system_info_t info;
   assert(lftp_api_system_get_info(ctx, &info) == LFTP_API_OK);
   return info.policy_sealed;
}

static int contains(const char *haystack, const char *needle)
{
   return haystack != 0 && strstr(haystack, needle) != 0;
}

// Text fields of returned structs are never NULL.
static void check_session_text(const lftp_api_session_info_t *i)
{
   assert(i->session_id && i->proto && i->host && i->port && i->user && i->connect_url);
   assert(i->remote_cwd && i->local_cwd && i->slot_name && i->last_error);
   assert(i->has_password == 0 || i->has_password == 1);
   assert(i->is_connected == 0 || i->is_connected == 1);
}

static int session_has(const lftp_api_session_info_t *i, const char *needle)
{
   return contains(i->session_id, needle) || contains(i->proto, needle) || contains(i->host, needle)
       || contains(i->port, needle) || contains(i->user, needle) || contains(i->connect_url, needle)
       || contains(i->remote_cwd, needle) || contains(i->local_cwd, needle)
       || contains(i->slot_name, needle) || contains(i->last_error, needle);
}

static void test_m2_null_guards_and_free_helpers()
{
   // a NULL context is refused everywhere
   lftp_api_session_info_t *info = 0;
   lftp_api_session_info_t *infos = 0;
   lftp_api_slot_entry_t *slot = 0;
   lftp_api_slot_entry_t *slots = 0;
   lftp_api_scache_entry_t *cached = 0;
   size_t count = 0;
   int closed = 0;
   lftp_api_session_open_params_t params;
   memset(&params, 0, sizeof(params));
   params.url_or_host = "ftp://127.0.0.1/";

   assert(lftp_api_policy_clear_allowed_protocols(0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_policy_add_allowed_protocol(0, "ftp") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_open(0, &params, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_get(0, "s1", &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_list(0, &infos, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_login(0, "s1", "u", "p", 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_anon(0, "s1", 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_cd(0, "s1", "x", 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_lcd(0, "s1", "x", &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_disconnect_idle(0, "s1", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_close(0, "s1", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_list(0, &slots, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_get(0, "a", &slot) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_assign_session(0, "a", "s1", &slot) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_set_url(0, "a", "ftp://h/", &slot) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_open_session(0, "a", &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_delete(0, "a") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_scache_list(0, &cached, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_scache_adopt(0, 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_scache_close(0, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_scache_clear(0, &closed) == LFTP_API_ERR_INVALID_ARGUMENT);

   // free helpers are no-ops on NULL
   lftp_api_session_info_free(0);
   lftp_api_session_info_array_free(0, 0);
   lftp_api_session_info_array_free(0, 5);
   lftp_api_slot_entry_free(0);
   lftp_api_slot_entry_array_free(0, 0);
   lftp_api_scache_entry_array_free(0, 0);

   // NULL params or outputs are refused before anything is changed (the policy stays unsealed)
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   lftp_api_session_info_t dummy_info;
   lftp_api_slot_entry_t dummy_slot;
   lftp_api_scache_entry_t dummy_cache;
   info = &dummy_info;
   assert(lftp_api_session_open(ctx, 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(info == 0);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(lftp_api_session_open(ctx, &params, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_get(ctx, "s1", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_login(ctx, "s1", "u", "p", 0, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_anon(ctx, "s1", 0, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_cd(ctx, "s1", "x", 0, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_lcd(ctx, "s1", "x", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_get(ctx, "a", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_assign_session(ctx, "a", "s1", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_set_url(ctx, "a", "ftp://h/", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_open_session(ctx, "a", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_scache_adopt(ctx, 0, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_scache_clear(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);

   infos = &dummy_info;
   slots = &dummy_slot;
   cached = &dummy_cache;
   count = 7;
   assert(lftp_api_session_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(count == 0);
   assert(lftp_api_session_list(ctx, &infos, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(infos == 0);
   assert(lftp_api_slot_list(ctx, &slots, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(slots == 0);
   assert(lftp_api_slot_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_scache_list(ctx, &cached, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(cached == 0);
   assert(lftp_api_scache_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(!is_sealed(ctx));

   // plain reads do not seal; mutations do
   assert(lftp_api_session_list(ctx, &infos, &count) == LFTP_API_OK);
   lftp_api_session_info_array_free(infos, count);
   assert(lftp_api_session_get(ctx, "nosuch", &info) == LFTP_API_ERR_NOT_FOUND);
   assert(info == 0);
   assert(lftp_api_slot_get(ctx, "nosuch", &slot) == LFTP_API_ERR_NOT_FOUND);
   assert(slot == 0);
   assert(lftp_api_slot_list(ctx, &slots, &count) == LFTP_API_OK);
   lftp_api_slot_entry_array_free(slots, count);
   assert(lftp_api_scache_list(ctx, &cached, &count) == LFTP_API_OK);
   lftp_api_scache_entry_array_free(cached, count);
   assert(!is_sealed(ctx));
   assert(lftp_api_session_close(ctx, "nosuch", 1) == LFTP_API_ERR_NOT_FOUND);
   assert(is_sealed(ctx));

   // invalid arguments of the remaining entrypoints
   assert(lftp_api_session_close(ctx, 0, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_delete(ctx, "nosuch") == LFTP_API_ERR_NOT_FOUND);
   assert(lftp_api_scache_close(ctx, -1) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_scache_adopt(ctx, -1, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(info == 0);

   lftp_api_ctx_destroy(ctx);
}

// Bounded copies (clang-tidy rejects strcpy/strcat); every use is size-checked.
static void copy_text(char *dst, size_t size, const char *src)
{
   size_t n = 0;
   while(src[n]) {
      assert(n + 1 < size);
      dst[n] = src[n];
      n++;
   }
   dst[n] = '\0';
}

static void join_path(char *dst, size_t size, const char *dir, const char *name)
{
   copy_text(dst, size, dir);
   size_t dl = strlen(dst);
   assert(dl + 1 < size);
   dst[dl] = '/';
   dst[dl + 1] = '\0';
   copy_text(dst + dl + 1, size - dl - 1, name);
}

static const char *const m2_sandbox_dirs[] = { "dir_a", "dir_a/sub", "dir_b" };

static void make_m2_sandbox(char *root_out, size_t size)
{
   char tmpl[] = "/tmp/lftp-c-abi-m2-XXXXXX";
   assert(mkdtemp(tmpl) != 0);
   char *resolved = realpath(tmpl, 0);
   assert(resolved != 0);
   copy_text(root_out, size, resolved);
   free(resolved);
   for(size_t i = 0; i < sizeof(m2_sandbox_dirs) / sizeof(m2_sandbox_dirs[0]); i++) {
      char path[512];
      join_path(path, sizeof(path), root_out, m2_sandbox_dirs[i]);
      assert(mkdir(path, 0700) == 0);
   }
}

static void remove_m2_sandbox(const char *root)
{
   for(size_t i = sizeof(m2_sandbox_dirs) / sizeof(m2_sandbox_dirs[0]); i-- > 0; ) {
      char path[512];
      join_path(path, sizeof(path), root, m2_sandbox_dirs[i]);
      assert(rmdir(path) == 0);
   }
   assert(rmdir(root) == 0);
}

static void test_m2_sessions_slots_scache_c_abi()
{
   char root[256];
   char dir_a[300];
   char dir_a_sub[320];
   make_m2_sandbox(root, sizeof(root));
   join_path(dir_a, sizeof(dir_a), root, "dir_a");
   join_path(dir_a_sub, sizeof(dir_a_sub), dir_a, "sub");

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   assert(lftp_api_policy_clear_allowed_local_dirs(ctx) == LFTP_API_OK);
   assert(lftp_api_policy_add_allowed_local_dir(ctx, root) == LFTP_API_OK);
   assert(lftp_api_policy_clear_allowed_protocols(ctx) == LFTP_API_OK);
   assert(lftp_api_policy_add_allowed_protocol(ctx, "ftp") == LFTP_API_OK);
   assert(lftp_api_policy_add_allowed_protocol(ctx, "file") == LFTP_API_OK);
   assert(lftp_api_policy_add_allowed_protocol(ctx, "bad/proto") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_policy_add_allowed_protocol(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);

   // start from an empty process-global connection cache
   int closed = -1;
   assert(lftp_api_scache_clear(ctx, &closed) == LFTP_API_OK);
   assert(closed >= 0);
   assert(is_sealed(ctx));   // scache_clear is a mutation and sealed the policy
   assert(lftp_api_policy_add_allowed_protocol(ctx, "http") == LFTP_API_ERR_POLICY_DENIED);
   assert(lftp_api_policy_clear_allowed_protocols(ctx) == LFTP_API_ERR_POLICY_DENIED);

   lftp_api_session_open_params_t p;
   lftp_api_session_info_t *info = 0;

   // a protocol outside the allowlist is denied; no output, no secret in the message
   memset(&p, 0, sizeof(p));
   p.url_or_host = "http://example.com";
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_ERR_POLICY_DENIED);
   assert(info == 0);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   memset(&p, 0, sizeof(p));
   p.url_or_host = "gopher://alice:s3cr3t@127.0.0.1/";
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_ERR_POLICY_DENIED);
   assert(info == 0);
   assert(!contains(lftp_api_last_error_message(ctx), "s3cr3t"));

   // a user without a password is refused (never resolved from ~/.netrc); "" is an explicit blank
   memset(&p, 0, sizeof(p));
   p.url_or_host = "127.0.0.1";
   p.proto = "ftp";
   p.user = "alice";
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(info == 0);
   p.password = "";
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
   assert(info != 0 && info->has_password == 0);   // a blank password is not "a password"
   check_session_text(info);
   assert(lftp_api_session_close(ctx, info->session_id, 1) == LFTP_API_OK);
   lftp_api_session_info_free(info);
   info = 0;

   // open an ftp session bound to a slot (nothing is contacted: verify is off)
   memset(&p, 0, sizeof(p));
   p.url_or_host = "127.0.0.1";
   p.proto = "ftp";
   p.port = "2121";
   p.user = "alice";
   p.password = "s3cr3t";
   p.slot_name = "s_main";
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
   assert(info != 0);
   check_session_text(info);
   char main_id[64];
   copy_text(main_id, sizeof(main_id), info->session_id);
   assert(!strcmp(info->proto, "ftp"));
   assert(!strcmp(info->host, "127.0.0.1"));
   assert(!strcmp(info->port, "2121"));
   assert(!strcmp(info->user, "alice"));
   assert(info->has_password == 1);
   assert(contains(info->connect_url, "***"));
   assert(!session_has(info, "s3cr3t"));
   assert(!strcmp(info->slot_name, "s_main"));
   assert(!strcmp(info->local_cwd, root));
   assert(info->is_connected == 0);
   assert(info->state == LFTP_API_SESSION_READY);
   assert(info->last_error_code == LFTP_API_OK);
   assert(!strcmp(info->last_error, ""));
   lftp_api_session_info_free(info);
   info = 0;

   // get and list
   assert(lftp_api_session_get(ctx, main_id, &info) == LFTP_API_OK);
   assert(!strcmp(info->session_id, main_id));
   lftp_api_session_info_free(info);
   info = 0;
   {
      lftp_api_session_info_t *items = 0;
      size_t n = 0;
      size_t found = 0;
      assert(lftp_api_session_list(ctx, &items, &n) == LFTP_API_OK);
      assert(n >= 1 && items != 0);
      for(size_t i = 0; i < n; i++) {
         check_session_text(&items[i]);
         assert(!session_has(&items[i], "s3cr3t"));
         if(!strcmp(items[i].session_id, main_id))
            found++;
      }
      assert(found == 1);
      lftp_api_session_info_array_free(items, n);
   }

   // cd (unverified), propagated to the bound slot; lcd confined
   assert(lftp_api_session_cd(ctx, main_id, "pub", 0, &info) == LFTP_API_OK);
   assert(!strcmp(info->remote_cwd, "~/pub"));
   assert(info->state == LFTP_API_SESSION_READY);
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_session_lcd(ctx, main_id, "dir_a", &info) == LFTP_API_OK);
   assert(!strcmp(info->local_cwd, dir_a));
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_session_lcd(ctx, main_id, "/etc", &info) == LFTP_API_ERR_POLICY_DENIED);
   assert(info == 0);
   assert(lftp_api_session_lcd(ctx, main_id, "..", &info) == LFTP_API_ERR_POLICY_DENIED);

   lftp_api_slot_entry_t *slot = 0;
   assert(lftp_api_slot_get(ctx, "s_main", &slot) == LFTP_API_OK);
   assert(!strcmp(slot->name, "s_main"));
   assert(!strcmp(slot->proto, "ftp"));
   assert(!strcmp(slot->user, "alice"));
   assert(slot->has_password == 1);
   assert(!strcmp(slot->remote_cwd, "~/pub"));
   assert(contains(slot->connect_url, "***") && !contains(slot->connect_url, "s3cr3t"));
   lftp_api_slot_entry_free(slot);
   slot = 0;
   {
      lftp_api_slot_entry_t *items = 0;
      size_t n = 0;
      assert(lftp_api_slot_list(ctx, &items, &n) == LFTP_API_OK);
      size_t found = 0;
      for(size_t i = 0; i < n; i++) {
         assert(items[i].name && items[i].connect_url && items[i].remote_cwd && items[i].host);
         assert(!contains(items[i].connect_url, "s3cr3t"));
         if(!strcmp(items[i].name, "s_main"))
            found++;
      }
      assert(found == 1);
      lftp_api_slot_entry_array_free(items, n);
   }

   // a slot opens an independent, unbound session
   assert(lftp_api_slot_open_session(ctx, "s_main", &info) == LFTP_API_OK);
   char clone_id[64];
   copy_text(clone_id, sizeof(clone_id), info->session_id);
   assert(strcmp(clone_id, main_id) != 0);
   assert(!strcmp(info->slot_name, ""));
   assert(!strcmp(info->remote_cwd, "~/pub"));
   assert(info->has_password == 1 && !session_has(info, "s3cr3t"));
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_slot_open_session(ctx, "missing_slot", &info) == LFTP_API_ERR_NOT_FOUND);
   assert(info == 0);

   // slot set_url goes through the validated pipeline; assign, delete
   assert(lftp_api_slot_set_url(ctx, "s_url", "ftp://bob:pw2@127.0.0.1:2222/x", &slot) == LFTP_API_OK);
   assert(!strcmp(slot->port, "2222"));
   assert(!strcmp(slot->user, "bob"));
   assert(slot->has_password == 1);
   assert(!contains(slot->connect_url, "pw2") && contains(slot->connect_url, "***"));
   lftp_api_slot_entry_free(slot);
   slot = 0;
   assert(lftp_api_slot_set_url(ctx, "s_bad", "gopher://127.0.0.1/", &slot) == LFTP_API_ERR_POLICY_DENIED);
   assert(slot == 0);
   assert(lftp_api_slot_get(ctx, "s_bad", &slot) == LFTP_API_ERR_NOT_FOUND);
   assert(lftp_api_slot_assign_session(ctx, "s_two", clone_id, &slot) == LFTP_API_OK);
   assert(!strcmp(slot->name, "s_two"));
   lftp_api_slot_entry_free(slot);
   slot = 0;
   assert(lftp_api_slot_assign_session(ctx, "s_two", "nosuch", &slot) == LFTP_API_ERR_NOT_FOUND);
   assert(slot == 0);
   assert(lftp_api_slot_delete(ctx, "s_url") == LFTP_API_OK);
   assert(lftp_api_slot_delete(ctx, "s_url") == LFTP_API_ERR_NOT_FOUND);

   // login (explicit password required) and anonymous login, both unverified
   assert(lftp_api_session_login(ctx, clone_id, "carol", 0, 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(info == 0);
   assert(lftp_api_session_login(ctx, clone_id, "carol", "pw3", 0, &info) == LFTP_API_OK);
   assert(!strcmp(info->user, "carol") && info->has_password == 1);
   assert(!session_has(info, "pw3"));
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_session_anon(ctx, clone_id, 0, &info) == LFTP_API_OK);
   assert(info->state == LFTP_API_SESSION_READY);
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_session_disconnect_idle(ctx, clone_id, 0) == LFTP_API_OK);
   assert(lftp_api_session_disconnect_idle(ctx, 0, 1) == LFTP_API_OK);
   assert(lftp_api_session_disconnect_idle(ctx, "nosuch", 0) == LFTP_API_ERR_NOT_FOUND);

   // file: sessions are confined; a verified open and cd are READY at once
   memset(&p, 0, sizeof(p));
   p.url_or_host = "file://";
   p.verify = 1;
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
   assert(info->state == LFTP_API_SESSION_READY);
   assert(!strcmp(info->remote_cwd, root));
   char file_id[64];
   copy_text(file_id, sizeof(file_id), info->session_id);
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_session_cd(ctx, file_id, "dir_a/sub", 1, &info) == LFTP_API_OK);
   assert(info->state == LFTP_API_SESSION_READY);
   assert(!strcmp(info->remote_cwd, dir_a_sub));
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_session_cd(ctx, file_id, "/etc", 1, &info) == LFTP_API_ERR_POLICY_DENIED);
   assert(info == 0);
   assert(lftp_api_session_close(ctx, file_id, 0) == LFTP_API_OK);   // a file: session is never pooled

   // connection cache: close without disconnect pools the session; list, adopt, close, clear
   assert(lftp_api_session_close(ctx, main_id, 0) == LFTP_API_OK);
   assert(lftp_api_session_get(ctx, main_id, &info) == LFTP_API_ERR_NOT_FOUND);
   lftp_api_scache_entry_t *cached = 0;
   size_t cached_n = 0;
   assert(lftp_api_scache_list(ctx, &cached, &cached_n) == LFTP_API_OK);
   assert(cached_n == 1 && cached != 0);
   assert(cached[0].pool_index >= 0);
   assert(!strcmp(cached[0].proto, "ftp") && !strcmp(cached[0].user, "alice"));
   assert(cached[0].has_password == 1 && cached[0].is_connected == 0);
   assert(contains(cached[0].connect_url, "***"));
   assert(!contains(cached[0].connect_url, "s3cr3t") && !contains(cached[0].remote_cwd, "s3cr3t"));
   assert(cached[0].host && cached[0].port && cached[0].remote_cwd);
   int pool_index = cached[0].pool_index;
   lftp_api_scache_entry_array_free(cached, cached_n);
   cached = 0;

   assert(lftp_api_scache_adopt(ctx, pool_index, &info) == LFTP_API_OK);
   assert(strcmp(info->session_id, main_id) != 0);   // ids are never reused
   assert(!strcmp(info->slot_name, ""));
   assert(!strcmp(info->user, "alice") && info->state == LFTP_API_SESSION_READY);
   assert(!session_has(info, "s3cr3t"));
   char adopted_id[64];
   copy_text(adopted_id, sizeof(adopted_id), info->session_id);
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_scache_adopt(ctx, pool_index, &info) == LFTP_API_ERR_NOT_FOUND);
   assert(info == 0);
   assert(lftp_api_scache_list(ctx, &cached, &cached_n) == LFTP_API_OK);
   assert(cached_n == 0 && cached == 0);

   assert(lftp_api_session_close(ctx, adopted_id, 0) == LFTP_API_OK);
   assert(lftp_api_scache_list(ctx, &cached, &cached_n) == LFTP_API_OK);
   assert(cached_n == 1);
   pool_index = cached[0].pool_index;
   lftp_api_scache_entry_array_free(cached, cached_n);
   assert(lftp_api_scache_close(ctx, pool_index) == LFTP_API_OK);
   assert(lftp_api_scache_close(ctx, pool_index) == LFTP_API_ERR_NOT_FOUND);
   assert(lftp_api_session_close(ctx, clone_id, 0) == LFTP_API_OK);
   closed = -1;
   assert(lftp_api_scache_clear(ctx, &closed) == LFTP_API_OK);
   assert(closed == 1);
   assert(lftp_api_scache_clear(ctx, &closed) == LFTP_API_OK && closed == 0);

   // a verifying session (loopback port 1: nothing listens) progresses only through
   // lftp_api_ctx_step, refuses changes while busy, and close cancels it
   memset(&p, 0, sizeof(p));
   p.url_or_host = "ftp://u:vpw@127.0.0.1:1/";
   p.verify = 1;
   p.slot_name = "s_verify";
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
   assert(info->state == LFTP_API_SESSION_VERIFYING);
   assert(!session_has(info, "vpw"));
   char verify_id[64];
   copy_text(verify_id, sizeof(verify_id), info->session_id);
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_session_cd(ctx, verify_id, "x", 0, &info) == LFTP_API_ERR_CONFLICT);
   assert(info == 0);
   for(int i = 0; i < 20; i++)
      assert(lftp_api_ctx_step(ctx) >= 0);
   assert(lftp_api_session_get(ctx, verify_id, &info) == LFTP_API_OK);
   assert(info->state != LFTP_API_SESSION_READY);   // the host never answers
   assert(!session_has(info, "vpw"));
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_session_close(ctx, verify_id, 0) == LFTP_API_OK);
   assert(lftp_api_scache_list(ctx, &cached, &cached_n) == LFTP_API_OK);
   assert(cached_n == 0);   // a session that never verified is not pooled
   assert(lftp_api_slot_get(ctx, "s_verify", &slot) == LFTP_API_ERR_NOT_FOUND);   // and never bound

   // leave one bound session, one open session and one verifying session behind
   memset(&p, 0, sizeof(p));
   p.url_or_host = "ftp://u:vpw@127.0.0.1:1/";
   p.verify = 1;
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
   assert(info->state == LFTP_API_SESSION_VERIFYING);
   lftp_api_session_info_free(info);
   info = 0;
   memset(&p, 0, sizeof(p));
   p.url_or_host = "ftp://127.0.0.1:2121/";
   p.slot_name = "s_bound";
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
   lftp_api_session_info_free(info);
   info = 0;
   memset(&p, 0, sizeof(p));
   p.url_or_host = "ftp://127.0.0.1:2121/";
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
   lftp_api_session_info_free(info);
   info = 0;
   for(int i = 0; i < 5; i++)
      assert(lftp_api_ctx_step(ctx) >= 0);
   lftp_api_ctx_destroy(ctx);

   // slots and the connection cache are process-global: a new context sees and cleans them
   ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   {
      lftp_api_slot_entry_t *items = 0;
      size_t n = 0;
      assert(lftp_api_slot_list(ctx, &items, &n) == LFTP_API_OK);
      size_t seen_bound = 0;
      for(size_t i = 0; i < n; i++) {
         if(!strcmp(items[i].name, "s_bound"))
            seen_bound++;
      }
      assert(seen_bound == 1);
      for(size_t i = 0; i < n; i++)
         assert(lftp_api_slot_delete(ctx, items[i].name) == LFTP_API_OK);
      lftp_api_slot_entry_array_free(items, n);
   }
   assert(lftp_api_scache_clear(ctx, &closed) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
   remove_m2_sandbox(root);
}

// api.h promises that every output is zeroed first, whatever else is wrong with the call.
static void test_m2_outputs_zeroed_on_refusal()
{
   lftp_api_session_info_t dummy_info;
   lftp_api_slot_entry_t dummy_slot;
   lftp_api_scache_entry_t dummy_cache;
   lftp_api_bookmark_entry_t dummy_bm;
   lftp_api_alias_entry_t dummy_al;
   lftp_api_cache_status_t dummy_status;
   lftp_api_session_info_t *info;
   lftp_api_slot_entry_t *slot;
   lftp_api_scache_entry_t *cached;
   lftp_api_bookmark_entry_t *bm;
   lftp_api_alias_entry_t *al;
   lftp_api_cache_status_t *status;
   size_t count;
   int closed;
   lftp_api_session_open_params_t params;
   memset(&params, 0, sizeof(params));
   params.url_or_host = "ftp://127.0.0.1/";

#define PRESET_ALL() do { info = &dummy_info; slot = &dummy_slot; cached = &dummy_cache; bm = &dummy_bm; \
      al = &dummy_al; status = &dummy_status; count = 7; closed = 7; } while(0)

   // NULL ctx
   PRESET_ALL();
   assert(lftp_api_session_open(0, &params, &info) == LFTP_API_ERR_INVALID_ARGUMENT && info == 0);
   PRESET_ALL();
   assert(lftp_api_session_get(0, "s1", &info) == LFTP_API_ERR_INVALID_ARGUMENT && info == 0);
   PRESET_ALL();
   assert(lftp_api_session_list(0, &info, &count) == LFTP_API_ERR_INVALID_ARGUMENT && info == 0 && count == 0);
   PRESET_ALL();
   assert(lftp_api_session_login(0, "s1", "u", "p", 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT && info == 0);
   PRESET_ALL();
   assert(lftp_api_session_anon(0, "s1", 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT && info == 0);
   PRESET_ALL();
   assert(lftp_api_session_cd(0, "s1", "x", 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT && info == 0);
   PRESET_ALL();
   assert(lftp_api_session_lcd(0, "s1", "x", &info) == LFTP_API_ERR_INVALID_ARGUMENT && info == 0);
   PRESET_ALL();
   assert(lftp_api_slot_list(0, &slot, &count) == LFTP_API_ERR_INVALID_ARGUMENT && slot == 0 && count == 0);
   PRESET_ALL();
   assert(lftp_api_slot_get(0, "a", &slot) == LFTP_API_ERR_INVALID_ARGUMENT && slot == 0);
   PRESET_ALL();
   assert(lftp_api_slot_assign_session(0, "a", "s1", &slot) == LFTP_API_ERR_INVALID_ARGUMENT && slot == 0);
   PRESET_ALL();
   assert(lftp_api_slot_set_url(0, "a", "ftp://h/", &slot) == LFTP_API_ERR_INVALID_ARGUMENT && slot == 0);
   PRESET_ALL();
   assert(lftp_api_slot_open_session(0, "a", &info) == LFTP_API_ERR_INVALID_ARGUMENT && info == 0);
   PRESET_ALL();
   assert(lftp_api_scache_list(0, &cached, &count) == LFTP_API_ERR_INVALID_ARGUMENT && cached == 0 && count == 0);
   PRESET_ALL();
   assert(lftp_api_scache_adopt(0, 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT && info == 0);
   PRESET_ALL();
   assert(lftp_api_scache_clear(0, &closed) == LFTP_API_ERR_INVALID_ARGUMENT && closed == 0);
   PRESET_ALL();
   assert(lftp_api_bookmark_list(0, &bm, &count) == LFTP_API_ERR_INVALID_ARGUMENT && bm == 0 && count == 0);
   PRESET_ALL();
   assert(lftp_api_bookmark_get(0, "a", &bm) == LFTP_API_ERR_INVALID_ARGUMENT && bm == 0);
   PRESET_ALL();
   assert(lftp_api_alias_list(0, &al, &count) == LFTP_API_ERR_INVALID_ARGUMENT && al == 0 && count == 0);
   PRESET_ALL();
   assert(lftp_api_alias_get(0, "a", &al) == LFTP_API_ERR_INVALID_ARGUMENT && al == 0);
   PRESET_ALL();
   assert(lftp_api_cache_get_status(0, &status) == LFTP_API_ERR_INVALID_ARGUMENT && status == 0);

   // a list call where only one output is NULL zeroes the other one
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   PRESET_ALL();
   assert(lftp_api_session_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT && count == 0);
   PRESET_ALL();
   assert(lftp_api_session_list(ctx, &info, 0) == LFTP_API_ERR_INVALID_ARGUMENT && info == 0);
   PRESET_ALL();
   assert(lftp_api_slot_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT && count == 0);
   PRESET_ALL();
   assert(lftp_api_slot_list(ctx, &slot, 0) == LFTP_API_ERR_INVALID_ARGUMENT && slot == 0);
   PRESET_ALL();
   assert(lftp_api_scache_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT && count == 0);
   PRESET_ALL();
   assert(lftp_api_scache_list(ctx, &cached, 0) == LFTP_API_ERR_INVALID_ARGUMENT && cached == 0);
   PRESET_ALL();
   assert(lftp_api_bookmark_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT && count == 0);
   PRESET_ALL();
   assert(lftp_api_bookmark_list(ctx, &bm, 0) == LFTP_API_ERR_INVALID_ARGUMENT && bm == 0);
   PRESET_ALL();
   assert(lftp_api_alias_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT && count == 0);
   PRESET_ALL();
   assert(lftp_api_alias_list(ctx, &al, 0) == LFTP_API_ERR_INVALID_ARGUMENT && al == 0);
#undef PRESET_ALL
   lftp_api_ctx_destroy(ctx);
}

static void test_m2_bookmarks_aliases_cache_null_guards()
{
   lftp_api_bookmark_entry_t *bm = 0;
   lftp_api_bookmark_entry_t *bms = 0;
   lftp_api_alias_entry_t *al = 0;
   lftp_api_alias_entry_t *als = 0;
   lftp_api_cache_status_t *status = 0;
   lftp_api_cache_config_t config;
   size_t count = 0;
   memset(&config, 0, sizeof(config));
   config.enable_tri = -1;
   config.max_bytes = -1;
   config.cache_empty_tri = -1;

   // a NULL context is refused everywhere
   assert(lftp_api_bookmark_list(0, &bms, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_bookmark_get(0, "a", &bm) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_bookmark_set(0, "a", "ftp://h/", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_bookmark_delete(0, "a") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_alias_list(0, &als, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_alias_get(0, "a", &al) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_alias_set(0, "a", "cls") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_alias_delete(0, "a") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_cache_get_status(0, &status) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_cache_flush(0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_cache_configure(0, &config) == LFTP_API_ERR_INVALID_ARGUMENT);

   // free helpers are no-ops on NULL
   lftp_api_bookmark_entry_free(0);
   lftp_api_bookmark_entry_array_free(0, 0);
   lftp_api_bookmark_entry_array_free(0, 5);
   lftp_api_alias_entry_free(0);
   lftp_api_alias_entry_array_free(0, 0);
   lftp_api_alias_entry_array_free(0, 5);
   lftp_api_cache_status_free(0);

   // NULL outputs and NULL config are refused before anything is changed
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   lftp_api_bookmark_entry_t dummy_bm;
   lftp_api_alias_entry_t dummy_al;
   lftp_api_cache_status_t dummy_status;
   bm = &dummy_bm;
   bms = &dummy_bm;
   al = &dummy_al;
   als = &dummy_al;
   status = &dummy_status;
   count = 7;
   assert(lftp_api_bookmark_get(ctx, "a", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_bookmark_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(count == 0);
   assert(lftp_api_bookmark_list(ctx, &bms, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(bms == 0);
   assert(lftp_api_alias_get(ctx, "a", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_alias_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_alias_list(ctx, &als, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(als == 0);
   assert(lftp_api_cache_get_status(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_cache_configure(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(!is_sealed(ctx));

   // reads do not seal; mutations do
   assert(lftp_api_bookmark_get(ctx, "nosuch-bm", &bm) == LFTP_API_ERR_NOT_FOUND);
   assert(bm == 0);
   assert(lftp_api_alias_get(ctx, "nosuch-al", &al) == LFTP_API_ERR_NOT_FOUND);
   assert(al == 0);
   assert(lftp_api_cache_get_status(ctx, &status) == LFTP_API_OK);
   assert(status != 0);
   lftp_api_cache_status_free(status);
   assert(!is_sealed(ctx));
   assert(lftp_api_bookmark_delete(ctx, "nosuch-bm") == LFTP_API_ERR_NOT_FOUND);
   assert(is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);

   ctx = lftp_api_ctx_create();
   assert(lftp_api_alias_delete(ctx, "nosuch-al") == LFTP_API_ERR_NOT_FOUND);
   assert(is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);
   ctx = lftp_api_ctx_create();
   assert(lftp_api_cache_flush(ctx) == LFTP_API_OK);
   assert(is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);
   ctx = lftp_api_ctx_create();
   assert(lftp_api_cache_configure(ctx, &config) == LFTP_API_OK);   // all "unchanged"
   assert(is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);
}

static const lftp_api_bookmark_entry_t *find_bookmark(const lftp_api_bookmark_entry_t *v, size_t n, const char *name)
{
   for(size_t i = 0; i < n; i++)
      if(!strcmp(v[i].name, name))
         return &v[i];
   return 0;
}

static const lftp_api_alias_entry_t *find_alias_entry(const lftp_api_alias_entry_t *v, size_t n, const char *name)
{
   for(size_t i = 0; i < n; i++)
      if(!strcmp(v[i].name, name))
         return &v[i];
   return 0;
}

static void test_m2_bookmarks_aliases_cache_c_abi()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   // keep the test from writing the user's bookmark file
   assert(lftp_api_policy_allow_tls_trust_mutation(ctx, 1) == LFTP_API_OK);   // bmk:auto-sync
   assert(lftp_api_settings_set(ctx, "bmk:auto-sync", 0, "no") == LFTP_API_OK);

   // bookmarks: the password is redacted on every read
   lftp_api_bookmark_entry_t *bm = 0;
   assert(lftp_api_bookmark_set(ctx, "c-abi-bm", "ftp://alice:s3cr3t@127.0.0.1:2121/pub", 1) == LFTP_API_OK);
   assert(lftp_api_bookmark_get(ctx, "c-abi-bm", &bm) == LFTP_API_OK);
   assert(bm && !strcmp(bm->name, "c-abi-bm"));
   assert(contains(bm->url, "alice") && contains(bm->url, "***") && !contains(bm->url, "s3cr3t"));
   lftp_api_bookmark_entry_free(bm);
   bm = 0;

   lftp_api_bookmark_entry_t *bms = 0;
   size_t count = 0;
   assert(lftp_api_bookmark_list(ctx, &bms, &count) == LFTP_API_OK);
   const lftp_api_bookmark_entry_t *found = find_bookmark(bms, count, "c-abi-bm");
   assert(found && !contains(found->url, "s3cr3t") && contains(found->url, "***"));
   for(size_t i = 0; i < count; i++)
      assert(bms[i].name && bms[i].url && !contains(bms[i].url, "s3cr3t"));
   lftp_api_bookmark_entry_array_free(bms, count);

   // a refused mutation leaves the output NULL and the message free of secrets
   assert(lftp_api_bookmark_set(ctx, "bad", "bm:c-abi-bm", 0) == LFTP_API_ERR_POLICY_DENIED);
   assert(lftp_api_bookmark_set(ctx, "bad name", "ftp://u:topsecret@h/", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(!contains(lftp_api_last_error_message(ctx), "topsecret"));
   assert(lftp_api_bookmark_get(ctx, "bad", &bm) == LFTP_API_ERR_NOT_FOUND);
   assert(bm == 0);

   assert(lftp_api_bookmark_delete(ctx, "c-abi-bm") == LFTP_API_OK);
   assert(lftp_api_bookmark_get(ctx, "c-abi-bm", &bm) == LFTP_API_ERR_NOT_FOUND);
   assert(bm == 0);
   assert(lftp_api_bookmark_delete(ctx, "c-abi-bm") == LFTP_API_ERR_NOT_FOUND);

   // aliases: a safe alias is stored, a host-execution alias is denied
   lftp_api_alias_entry_t *al = 0;
   assert(lftp_api_alias_set(ctx, "c-abi-ll", "cls -la") == LFTP_API_OK);
   assert(lftp_api_alias_set(ctx, "c-abi-id", "!id") == LFTP_API_ERR_POLICY_DENIED);
   assert(lftp_api_alias_get(ctx, "c-abi-id", &al) == LFTP_API_ERR_NOT_FOUND);
   assert(al == 0);
   assert(lftp_api_alias_set(ctx, "c-abi-pw", "open ftp://bob:pw123@example.com/pub") == LFTP_API_OK);
   assert(lftp_api_alias_get(ctx, "c-abi-ll", &al) == LFTP_API_OK);
   assert(al && !strcmp(al->name, "c-abi-ll") && !strcmp(al->value, "cls -la"));
   lftp_api_alias_entry_free(al);
   al = 0;
   assert(lftp_api_alias_get(ctx, "c-abi-pw", &al) == LFTP_API_OK);
   assert(al && contains(al->value, "bob") && contains(al->value, "***") && !contains(al->value, "pw123"));
   lftp_api_alias_entry_free(al);

   lftp_api_alias_entry_t *als = 0;
   count = 0;
   assert(lftp_api_alias_list(ctx, &als, &count) == LFTP_API_OK);
   const lftp_api_alias_entry_t *afound = find_alias_entry(als, count, "c-abi-ll");
   assert(afound && !strcmp(afound->value, "cls -la"));
   afound = find_alias_entry(als, count, "c-abi-pw");
   assert(afound && !contains(afound->value, "pw123"));
   assert(find_alias_entry(als, count, "c-abi-id") == 0);
   lftp_api_alias_entry_array_free(als, count);
   assert(lftp_api_alias_delete(ctx, "c-abi-ll") == LFTP_API_OK);
   assert(lftp_api_alias_delete(ctx, "c-abi-pw") == LFTP_API_OK);
   assert(lftp_api_alias_delete(ctx, "c-abi-ll") == LFTP_API_ERR_NOT_FOUND);

   // listing cache: configure, read back, keep unchanged values, reject bad ones
   lftp_api_cache_config_t config;
   lftp_api_cache_status_t *status = 0;
   memset(&config, 0, sizeof(config));
   config.enable_tri = 0;
   config.max_bytes = 4096;
   config.expire = "10m";
   config.expire_negative = "30s";
   config.cache_empty_tri = 1;
   assert(lftp_api_cache_configure(ctx, &config) == LFTP_API_OK);
   assert(lftp_api_cache_get_status(ctx, &status) == LFTP_API_OK);
   assert(status->enabled == 0 && status->max_bytes == 4096 && status->cache_empty_listings == 1);
   assert(status->expire && status->expire_negative && status->entry_count >= 0 && status->bytes_used >= 0);
   lftp_api_cache_status_free(status);
   status = 0;

   memset(&config, 0, sizeof(config));
   config.enable_tri = 1;
   config.max_bytes = -1;      // unchanged
   config.cache_empty_tri = -1;   // unchanged
   assert(lftp_api_cache_configure(ctx, &config) == LFTP_API_OK);
   assert(lftp_api_cache_get_status(ctx, &status) == LFTP_API_OK);
   assert(status->enabled == 1 && status->max_bytes == 4096 && status->cache_empty_listings == 1);
   lftp_api_cache_status_free(status);
   status = 0;

   config.enable_tri = 7;
   assert(lftp_api_cache_configure(ctx, &config) == LFTP_API_ERR_INVALID_ARGUMENT);
   config.enable_tri = -1;
   config.expire = "not-an-interval";
   assert(lftp_api_cache_configure(ctx, &config) == LFTP_API_ERR_INVALID_ARGUMENT);
   config.expire = "inf\n!id #";
   assert(lftp_api_cache_configure(ctx, &config) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_cache_get_status(ctx, &status) == LFTP_API_OK);   // nothing was applied
   assert(status->enabled == 1 && status->max_bytes == 4096);
   lftp_api_cache_status_free(status);

   assert(lftp_api_cache_flush(ctx) == LFTP_API_OK);
   status = 0;
   assert(lftp_api_cache_get_status(ctx, &status) == LFTP_API_OK);
   assert(status->entry_count == 0 && status->bytes_used == 0);
   lftp_api_cache_status_free(status);

   // restore the process-global defaults for later tests
   memset(&config, 0, sizeof(config));
   config.enable_tri = 1;
   config.max_bytes = 16L * 1024 * 1024;
   config.expire = "60m";
   config.expire_negative = "1m";
   config.cache_empty_tri = 0;
   assert(lftp_api_cache_configure(ctx, &config) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
}

static int task_count(lftp_api_ctx_t *ctx)
{
   lftp_api_system_info_t info;
   memset(&info, 0, sizeof(info));
   assert(lftp_api_system_get_info(ctx, &info) == LFTP_API_OK);
   return info.active_sm_tasks;
}

// Destroying a context releases the tasks it deleted at once, not at somebody else's next step.
static void test_m2_ctx_destroy_collects_deleted_tasks()
{
   lftp_api_ctx_destroy(0);   // still a no-op

   lftp_api_ctx_t *observer = lftp_api_ctx_create();
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(observer != 0 && ctx != 0);
   (void)lftp_api_ctx_step(observer);
   int before = task_count(observer);

   lftp_api_session_open_params_t p;
   lftp_api_session_info_t *info = 0;
   for(int i = 0; i < 3; i++) {
      memset(&p, 0, sizeof(p));
      p.url_or_host = "127.0.0.1";
      p.proto = "ftp";
      p.user = "u";
      p.password = "pw";
      assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
      lftp_api_session_info_free(info);
      info = 0;
   }
   assert(task_count(observer) > before);

   lftp_api_ctx_destroy(ctx);
   assert(task_count(observer) == before);   // no Step() or Schedule() ran in between
   lftp_api_ctx_destroy(observer);
}

// Step() must tick verifications: a refused connection ends in ERROR without anybody else's help.
static void test_m2_step_ticks_verification_to_error()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   assert(lftp_api_settings_set(ctx, "net:max-retries", 0, "1") == LFTP_API_OK);
   assert(lftp_api_settings_set(ctx, "net:reconnect-interval-base", 0, "1") == LFTP_API_OK);
   assert(lftp_api_settings_set(ctx, "net:reconnect-interval-max", 0, "1") == LFTP_API_OK);
   assert(lftp_api_settings_set(ctx, "net:timeout", 0, "5") == LFTP_API_OK);

   lftp_api_session_open_params_t p;
   lftp_api_session_info_t *info = 0;
   memset(&p, 0, sizeof(p));
   p.url_or_host = "ftp://u:vpw@127.0.0.1:1/";   // nothing listens on port 1
   p.verify = 1;
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
   assert(info->state == LFTP_API_SESSION_VERIFYING);
   char id[64];
   copy_text(id, sizeof(id), info->session_id);
   lftp_api_session_info_free(info);
   info = 0;

   int state = LFTP_API_SESSION_VERIFYING;
   for(int i = 0; i < 400 && state == LFTP_API_SESSION_VERIFYING; i++) {
      (void)lftp_api_ctx_step(ctx);
      assert(lftp_api_session_get(ctx, id, &info) == LFTP_API_OK);
      state = info->state;
      if(state == LFTP_API_SESSION_VERIFYING) {
         lftp_api_session_info_free(info);
         info = 0;
         usleep(25 * 1000);   // at most about ten seconds in all
      }
   }
   assert(state == LFTP_API_SESSION_ERROR);
   assert(info->last_error_code != LFTP_API_OK);
   assert(info->last_error[0] != '\0');
   assert(!contains(info->last_error, "vpw") && !session_has(info, "vpw"));
   lftp_api_session_info_free(info);
   info = 0;

   // the session accepts changes again
   assert(lftp_api_session_cd(ctx, id, "/pub", 0, &info) == LFTP_API_OK);
   assert(info->state == LFTP_API_SESSION_READY);
   lftp_api_session_info_free(info);
   info = 0;
   assert(lftp_api_session_close(ctx, id, 1) == LFTP_API_OK);

   assert(lftp_api_settings_unset(ctx, "net:max-retries", 0) == LFTP_API_OK);
   assert(lftp_api_settings_unset(ctx, "net:reconnect-interval-base", 0) == LFTP_API_OK);
   assert(lftp_api_settings_unset(ctx, "net:reconnect-interval-max", 0) == LFTP_API_OK);
   assert(lftp_api_settings_unset(ctx, "net:timeout", 0) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
}

// ---------------------------------------------------------------------------
// Milestone 3: filesystem operations
// ---------------------------------------------------------------------------

static void make_file(const char *path, const char *content)
{
   int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
   assert(fd >= 0);
   const size_t n = strlen(content);
   assert(write(fd, content, n) == static_cast<ssize_t>(n));
   assert(close(fd) == 0);
}

static void make_sandbox(char *root_out, size_t size)
{
   char tmpl[] = "/tmp/lftp-c-abi-fs-XXXXXX";
   assert(mkdtemp(tmpl) != 0);
   char *resolved = realpath(tmpl, 0);
   assert(resolved != 0);
   copy_text(root_out, size, resolved);
   free(resolved);
}

static void set_local_root(lftp_api_ctx_t *ctx, const char *root)
{
   assert(lftp_api_policy_clear_allowed_local_dirs(ctx) == LFTP_API_OK);
   assert(lftp_api_policy_add_allowed_local_dir(ctx, root) == LFTP_API_OK);
}

// A new context has no local folder; the system information counts them.
static void test_no_local_folder_until_added()
{
   char root[PATH_MAX];
   make_sandbox(root, sizeof(root));
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   lftp_api_system_info_t info;
   assert(lftp_api_system_get_info(ctx, &info) == LFTP_API_OK);
   assert(info.allowed_local_dir_count == 0);

   lftp_api_session_open_params_t p;
   memset(&p, 0, sizeof(p));
   p.url_or_host = "file:///tmp";
   lftp_api_session_info_t *s = 0;
   assert(lftp_api_session_open(ctx, &p, &s) == LFTP_API_ERR_POLICY_DENIED && s == 0);
   assert(contains(lftp_api_last_error_message(ctx), "lftp_api_policy_add_allowed_local_dir"));
   lftp_api_ctx_destroy(ctx);

   ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   assert(lftp_api_policy_add_allowed_local_dir(ctx, "/") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_policy_add_allowed_local_dir(ctx, root) == LFTP_API_OK);
   assert(lftp_api_system_get_info(ctx, &info) == LFTP_API_OK);
   assert(info.allowed_local_dir_count == 1);
   lftp_api_ctx_destroy(ctx);
   assert(rmdir(root) == 0);
}

// Opens a session without verifying it: nothing is contacted until a step.
static void open_url(lftp_api_ctx_t *ctx, const char *url, char *id, size_t size)
{
   lftp_api_session_open_params_t p;
   memset(&p, 0, sizeof(p));
   p.url_or_host = url;
   lftp_api_session_info_t *info = 0;
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
   copy_text(id, size, info->session_id);
   lftp_api_session_info_free(info);
}

static void open_file_session(lftp_api_ctx_t *ctx, const char *root, char *id, size_t size)
{
   char url[320];
   copy_text(url, sizeof(url), "file://");
   copy_text(url + 7, sizeof(url) - 7, root);
   open_url(ctx, url, id, size);
}

static const char *const ftp_url = "ftp://u:pw@127.0.0.1:1/";   // nothing listens on port 1

// Starts a list with default parameters; the operation id is copied to `op_id`.
static void start_list(lftp_api_ctx_t *ctx, const char *sid, const char *path, char *op_id, size_t size)
{
   lftp_api_fs_list_params_t p;
   memset(&p, 0, sizeof(p));
   p.path = path;
   lftp_api_fs_op_t *op = 0;
   assert(lftp_api_fs_list(ctx, sid, &p, &op) == LFTP_API_OK);
   assert(op != 0 && op->state == LFTP_API_FS_RUNNING);
   copy_text(op_id, size, op->op_id);
   lftp_api_fs_op_free(op);
}

static lftp_api_fs_op_state_t fs_state(lftp_api_ctx_t *ctx, const char *op_id)
{
   lftp_api_fs_op_t *op = 0;
   assert(lftp_api_fs_op_get(ctx, op_id, &op) == LFTP_API_OK);
   const lftp_api_fs_op_state_t state = op->state;
   lftp_api_fs_op_free(op);
   return state;
}

// Steps until the operation has ended; the caller frees the result.
static lftp_api_fs_op_t *wait_fs_op(lftp_api_ctx_t *ctx, const char *op_id)
{
   for(int i = 0; i < 4000; i++) {
      lftp_api_fs_op_t *op = 0;
      assert(lftp_api_fs_op_get(ctx, op_id, &op) == LFTP_API_OK);
      if(op->state != LFTP_API_FS_RUNNING)
         return op;
      lftp_api_fs_op_free(op);
      (void)lftp_api_ctx_step(ctx);
      usleep(1000);
   }
   assert(!"the operation did not end");
   return 0;
}

static void test_m3_null_guards_and_free_helpers()
{
   lftp_api_fs_list_params_t params;
   memset(&params, 0, sizeof(params));
   static lftp_api_fs_op_t dummy_op;
   static lftp_api_fs_entry_t dummy_entry;
   static lftp_api_fs_item_error_t dummy_error;
   lftp_api_fs_op_t *op = &dummy_op;
   lftp_api_fs_entry_t *entries = &dummy_entry;
   lftp_api_fs_item_error_t *errors = &dummy_error;
   size_t count = 7;

   // NULL ctx: refused, and every output is still zeroed
   assert(lftp_api_fs_list(0, "s1", &params, &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0);
   op = &dummy_op;
   assert(lftp_api_fs_op_get(0, "f1", &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0);
   op = &dummy_op;
   assert(lftp_api_fs_op_list(0, &op, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0 && count == 0);
   count = 7;
   assert(lftp_api_fs_op_entries(0, "f1", 0, 0, &entries, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(entries == 0 && count == 0);
   count = 7;
   assert(lftp_api_fs_op_errors(0, "f1", &errors, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(errors == 0 && count == 0);
   assert(lftp_api_fs_op_cancel(0, "f1") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_fs_op_release(0, "f1") == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);

   // NULL params, session id and output: refused before the policy is sealed
   op = &dummy_op;
   assert(lftp_api_fs_list(ctx, "s1", 0, &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   op = &dummy_op;
   assert(lftp_api_fs_list(ctx, 0, &params, &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(lftp_api_fs_list(ctx, "s1", &params, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(!is_sealed(ctx));

   // NULL operation id
   op = &dummy_op;
   assert(lftp_api_fs_op_get(ctx, 0, &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0);
   count = 7;
   assert(lftp_api_fs_op_entries(ctx, 0, 0, 0, &entries, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(entries == 0 && count == 0);
   count = 7;
   assert(lftp_api_fs_op_errors(ctx, 0, &errors, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(errors == 0 && count == 0);
   assert(lftp_api_fs_op_cancel(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_fs_op_release(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);

   // NULL outputs; the other output of a pair is zeroed
   assert(lftp_api_fs_op_get(ctx, "f1", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   count = 7;
   assert(lftp_api_fs_op_list(ctx, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(count == 0);
   op = &dummy_op;
   assert(lftp_api_fs_op_list(ctx, &op, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0);
   count = 7;
   assert(lftp_api_fs_op_entries(ctx, "f1", 0, 0, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(count == 0);
   entries = &dummy_entry;
   assert(lftp_api_fs_op_entries(ctx, "f1", 0, 0, &entries, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(entries == 0);
   count = 7;
   assert(lftp_api_fs_op_errors(ctx, "f1", 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(count == 0);
   errors = &dummy_error;
   assert(lftp_api_fs_op_errors(ctx, "f1", &errors, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(errors == 0);

   lftp_api_fs_op_free(0);
   lftp_api_fs_op_array_free(0, 0);
   lftp_api_fs_op_array_free(0, 5);
   lftp_api_fs_entry_array_free(0, 0);
   lftp_api_fs_entry_array_free(0, 5);
   lftp_api_fs_item_error_array_free(0, 0);
   lftp_api_fs_item_error_array_free(0, 5);

   // reading, cancel and release do not seal
   op = &dummy_op;
   assert(lftp_api_fs_op_get(ctx, "f999", &op) == LFTP_API_ERR_NOT_FOUND);
   assert(op == 0);
   op = &dummy_op;
   count = 7;
   assert(lftp_api_fs_op_list(ctx, &op, &count) == LFTP_API_OK);
   assert(op == 0 && count == 0);   // an empty list is NULL and 0
   assert(lftp_api_fs_op_entries(ctx, "f999", 0, 0, &entries, &count) == LFTP_API_ERR_NOT_FOUND);
   assert(lftp_api_fs_op_errors(ctx, "f999", &errors, &count) == LFTP_API_ERR_NOT_FOUND);
   assert(lftp_api_fs_op_cancel(ctx, "f999") == LFTP_API_ERR_NOT_FOUND);
   assert(lftp_api_fs_op_release(ctx, "f999") == LFTP_API_ERR_NOT_FOUND);
   assert(!is_sealed(ctx));

   // a start that the service refuses has sealed: an empty session id is not NULL
   op = &dummy_op;
   assert(lftp_api_fs_list(ctx, "", &params, &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0 && is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);

   ctx = lftp_api_ctx_create();
   assert(!is_sealed(ctx));
   op = &dummy_op;
   assert(lftp_api_fs_list(ctx, "s999", &params, &op) == LFTP_API_ERR_NOT_FOUND);
   assert(op == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(is_sealed(ctx));   // asked last: a successful call clears the message
   lftp_api_ctx_destroy(ctx);
}

static const long long big_size = 5LL * 1024 * 1024 * 1024;   // above 32 bits
static const long long big_mtime = 4294967301LL;              // above 32 bits

static void check_entry_text(const lftp_api_fs_entry_t *e)
{
   assert(e->name != 0 && e->path != 0 && e->user != 0 && e->group != 0 && e->link_target != 0);
}

static void test_m3_read_operations()
{
   char root[256];
   char a_txt[300], big[300], dir[300], inner[320], link_path[300];
   make_sandbox(root, sizeof(root));
   join_path(a_txt, sizeof(a_txt), root, "a.txt");
   join_path(big, sizeof(big), root, "big");
   join_path(dir, sizeof(dir), root, "dir");
   join_path(inner, sizeof(inner), dir, "inner");
   join_path(link_path, sizeof(link_path), root, "link");
   make_file(a_txt, "hello");
   assert(chmod(a_txt, 0640) == 0);
   make_file(big, "");
   assert(truncate(big, static_cast<off_t>(big_size)) == 0);   // sparse
   struct timespec times[2];
   times[0].tv_sec = static_cast<time_t>(big_mtime);
   times[0].tv_nsec = 0;
   times[1] = times[0];
   assert(utimensat(AT_FDCWD, big, times, 0) == 0);
   assert(mkdir(dir, 0700) == 0);
   make_file(inner, "xy");
   assert(symlink("a.txt", link_path) == 0);
   struct stat st;
   assert(stat(a_txt, &st) == 0);

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   lftp_api_fs_op_t *op = 0;
   assert(lftp_api_fs_op_get(ctx, "f1", &op) == LFTP_API_ERR_NOT_FOUND);
   assert(!is_sealed(ctx));   // a getter on a fresh context does not seal

   char sid[64];
   open_file_session(ctx, root, sid, sizeof(sid));

   // a zeroed params struct: the session's directory, default limits
   lftp_api_fs_list_params_t params;
   memset(&params, 0, sizeof(params));
   assert(lftp_api_fs_list(ctx, sid, &params, &op) == LFTP_API_OK);
   assert(op != 0 && op->state == LFTP_API_FS_RUNNING && op->kind == LFTP_API_FS_LIST);
   assert(!strcmp(op->session_id, sid) && op->op_id[0] != '\0');
   char op_id[64];
   copy_text(op_id, sizeof(op_id), op->op_id);
   lftp_api_fs_op_free(op);

   op = wait_fs_op(ctx, op_id);
   assert(op->state == LFTP_API_FS_DONE && op->kind == LFTP_API_FS_LIST);
   assert(!strcmp(op->op_id, op_id) && !strcmp(op->session_id, sid));
   assert(op->error_code == LFTP_API_OK && !strcmp(op->error_message, ""));
   assert(op->entry_count == 4 && op->byte_count == 0);
   assert(op->items_ok == 4 && op->items_failed == 0 && op->truncated == 0);

   lftp_api_fs_entry_t *entries = 0;
   size_t count = 0;
   assert(lftp_api_fs_op_entries(ctx, op_id, 0, 0, &entries, &count) == LFTP_API_OK);
   assert(count == 4);
   for(size_t i = 0; i < count; i++)
      check_entry_text(&entries[i]);
   const lftp_api_fs_entry_t *e = &entries[0];
   assert(!strcmp(e->name, "a.txt") && !strcmp(e->path, "a.txt") && e->operable == 1);
   assert(e->type == LFTP_API_FS_TYPE_FILE && e->depth == 0);
   assert(e->has_size == 1 && e->size == 5);
   assert(e->has_mtime == 1 && e->mtime == static_cast<long long>(st.st_mtime) && e->mtime_precision == 0);
   assert(e->has_mode == 1 && e->mode == 0640);
   assert(e->user[0] != '\0' && e->group[0] != '\0' && e->nlinks == 1);
   assert(!strcmp(e->link_target, "") && e->du_files == 0);
   e = &entries[1];
   assert(!strcmp(e->name, "big") && e->size == big_size && e->mtime == big_mtime);
   assert(!strcmp(entries[2].name, "dir") && entries[2].type == LFTP_API_FS_TYPE_DIRECTORY);
   assert(!strcmp(entries[3].name, "link") && entries[3].type == LFTP_API_FS_TYPE_SYMLINK);
   assert(!strcmp(entries[3].link_target, "a.txt"));

   // paging
   lftp_api_fs_entry_t *page = 0;
   size_t n = 0;
   assert(lftp_api_fs_op_entries(ctx, op_id, 0, 2, &page, &n) == LFTP_API_OK);
   assert(n == 2 && !strcmp(page[0].name, "a.txt") && !strcmp(page[1].name, "big"));
   lftp_api_fs_entry_array_free(page, n);
   assert(lftp_api_fs_op_entries(ctx, op_id, 2, 2, &page, &n) == LFTP_API_OK);
   assert(n == 2 && !strcmp(page[0].name, "dir") && !strcmp(page[1].name, "link"));
   lftp_api_fs_entry_array_free(page, n);
   assert(lftp_api_fs_op_entries(ctx, op_id, 3, 100, &page, &n) == LFTP_API_OK);
   assert(n == 1 && !strcmp(page[0].name, "link"));
   lftp_api_fs_entry_array_free(page, n);
   assert(lftp_api_fs_op_entries(ctx, op_id, 4, 0, &page, &n) == LFTP_API_OK);
   assert(page == 0 && n == 0);
   assert(lftp_api_fs_op_entries(ctx, op_id, 1000, 0, &page, &n) == LFTP_API_OK);
   assert(page == 0 && n == 0);
   assert(lftp_api_fs_op_entries(ctx, op_id, -1, 0, &page, &n) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(page == 0 && n == 0);
   assert(lftp_api_fs_op_entries(ctx, op_id, 0, -1, &page, &n) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(page == 0 && n == 0);

   lftp_api_fs_item_error_t *errors = 0;
   assert(lftp_api_fs_op_errors(ctx, op_id, &errors, &n) == LFTP_API_OK);
   assert(errors == 0 && n == 0);

   lftp_api_fs_op_t *ops = 0;
   size_t op_count = 0;
   assert(lftp_api_fs_op_list(ctx, &ops, &op_count) == LFTP_API_OK);
   assert(op_count == 1 && !strcmp(ops[0].op_id, op_id) && ops[0].state == LFTP_API_FS_DONE);

   assert(lftp_api_fs_op_cancel(ctx, op_id) == LFTP_API_ERR_CONFLICT);   // it has ended
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);
   lftp_api_fs_op_t *gone = 0;
   assert(lftp_api_fs_op_get(ctx, op_id, &gone) == LFTP_API_ERR_NOT_FOUND);
   assert(gone == 0);
   assert(lftp_api_fs_op_entries(ctx, op_id, 0, 0, &page, &n) == LFTP_API_ERR_NOT_FOUND);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_ERR_NOT_FOUND);

   // the parameter strings are copied during the call
   char path_text[16], sid_text[64];
   copy_text(path_text, sizeof(path_text), "dir");
   copy_text(sid_text, sizeof(sid_text), sid);
   char copied_id[64];
   start_list(ctx, sid_text, path_text, copied_id, sizeof(copied_id));
   memset(path_text, 'x', sizeof(path_text) - 1);
   memset(sid_text, 'x', sizeof(sid_text) - 1);
   lftp_api_fs_op_t *copied = wait_fs_op(ctx, copied_id);
   assert(copied->state == LFTP_API_FS_DONE && !strcmp(copied->session_id, sid));
   lftp_api_fs_op_free(copied);
   assert(lftp_api_fs_op_entries(ctx, copied_id, 0, 0, &page, &n) == LFTP_API_OK);
   assert(n == 1 && !strcmp(page[0].name, "inner") && !strcmp(page[0].path, "dir/inner"));
   lftp_api_fs_entry_array_free(page, n);
   assert(lftp_api_fs_op_release(ctx, copied_id) == LFTP_API_OK);

   // limits reach the service
   memset(&params, 0, sizeof(params));
   params.limits.max_entries = 2;
   lftp_api_fs_op_t *limited = 0;
   assert(lftp_api_fs_list(ctx, sid, &params, &limited) == LFTP_API_OK);
   char limited_id[64];
   copy_text(limited_id, sizeof(limited_id), limited->op_id);
   lftp_api_fs_op_free(limited);
   limited = wait_fs_op(ctx, limited_id);
   assert(limited->state == LFTP_API_FS_DONE && limited->entry_count == 2);
   assert(limited->truncated == LFTP_API_FS_TRUNC_ENTRIES);
   lftp_api_fs_op_free(limited);
   assert(lftp_api_fs_op_release(ctx, limited_id) == LFTP_API_OK);
   params.limits.max_entries = -1;
   limited = 0;
   assert(lftp_api_fs_list(ctx, sid, &params, &limited) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(limited == 0);

   // a failed operation carries its code and text
   char failed_id[64];
   start_list(ctx, sid, "nope", failed_id, sizeof(failed_id));
   lftp_api_fs_op_t *failed = wait_fs_op(ctx, failed_id);
   assert(failed->state == LFTP_API_FS_FAILED && failed->error_code == LFTP_API_ERR_NOT_FOUND);
   assert(failed->error_message[0] != '\0');

   // closing the session and destroying the context leave the returned copies alone
   assert(lftp_api_fs_op_release(ctx, failed_id) == LFTP_API_OK);
   assert(lftp_api_session_close(ctx, sid, 1) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
   assert(!strcmp(op->op_id, op_id) && !strcmp(op->session_id, sid) && !strcmp(op->error_message, ""));
   assert(!strcmp(ops[0].op_id, op_id) && !strcmp(ops[0].session_id, sid));
   assert(failed->error_message[0] != '\0' && strlen(failed->error_message) > 0);
   assert(!strcmp(entries[0].name, "a.txt") && !strcmp(entries[0].path, "a.txt"));
   assert(entries[0].user[0] != '\0' && entries[0].group[0] != '\0');
   assert(!strcmp(entries[3].link_target, "a.txt"));
   lftp_api_fs_op_free(op);
   lftp_api_fs_op_free(failed);
   lftp_api_fs_op_array_free(ops, op_count);
   lftp_api_fs_entry_array_free(entries, count);

   assert(unlink(link_path) == 0 && unlink(inner) == 0 && rmdir(dir) == 0);
   assert(unlink(big) == 0 && unlink(a_txt) == 0 && rmdir(root) == 0);
}

// Cancel, release and timeout on an operation that is still running.
static void test_m3_running_operation_controls()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   char sid[64], op_id[64];
   open_url(ctx, ftp_url, sid, sizeof(sid));

   start_list(ctx, sid, 0, op_id, sizeof(op_id));
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_fs_op_cancel(ctx, op_id) == LFTP_API_OK);
   lftp_api_fs_op_t *op = 0;
   assert(lftp_api_fs_op_get(ctx, op_id, &op) == LFTP_API_OK);
   assert(op->state == LFTP_API_FS_CANCELLED && op->error_code == LFTP_API_OK);
   lftp_api_fs_op_free(op);
   assert(lftp_api_fs_op_cancel(ctx, op_id) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);

   lftp_api_fs_list_params_t params;
   memset(&params, 0, sizeof(params));
   params.limits.timeout_ms = 1;
   op = 0;
   assert(lftp_api_fs_list(ctx, sid, &params, &op) == LFTP_API_OK);
   copy_text(op_id, sizeof(op_id), op->op_id);
   lftp_api_fs_op_free(op);
   usleep(5000);
   (void)lftp_api_ctx_step(ctx);
   assert(lftp_api_fs_op_get(ctx, op_id, &op) == LFTP_API_OK);
   assert(op->state == LFTP_API_FS_FAILED && op->error_code == LFTP_API_ERR_TIMEOUT);
   lftp_api_fs_op_free(op);
   assert(lftp_api_session_close(ctx, sid, 1) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
}

// A session that is closed or logged in again cancels its own running operations only.
static void test_m3_session_calls_release_operations()
{
   char root[256];
   make_sandbox(root, sizeof(root));
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   char a[64], b[64], f[64];
   open_url(ctx, ftp_url, a, sizeof(a));
   open_url(ctx, ftp_url, b, sizeof(b));
   open_file_session(ctx, root, f, sizeof(f));

   // nothing steps, so every operation stays where it is unless a call moves it
   char op_a[64], op_b[64], op_f[64];
   start_list(ctx, a, 0, op_a, sizeof(op_a));
   start_list(ctx, b, 0, op_b, sizeof(op_b));
   start_list(ctx, f, 0, op_f, sizeof(op_f));

   // a refused call cancels nothing
   lftp_api_session_info_t *info = 0;
   assert(lftp_api_session_login(ctx, a, "u", 0, 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_login(ctx, f, "u", "pw", 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_anon(ctx, f, 0, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_session_close(ctx, "nosuch", 1) == LFTP_API_ERR_NOT_FOUND);
   assert(lftp_api_session_disconnect_idle(ctx, "nosuch", 0) == LFTP_API_ERR_NOT_FOUND);
   assert(fs_state(ctx, op_a) == LFTP_API_FS_RUNNING);
   assert(fs_state(ctx, op_b) == LFTP_API_FS_RUNNING);
   assert(fs_state(ctx, op_f) == LFTP_API_FS_RUNNING);

   // neither disconnect_idle nor cd stops a running operation
   assert(lftp_api_session_disconnect_idle(ctx, a, 0) == LFTP_API_OK);
   assert(lftp_api_session_disconnect_idle(ctx, 0, 1) == LFTP_API_OK);
   assert(lftp_api_session_cd(ctx, a, "/elsewhere", 0, &info) == LFTP_API_OK);
   lftp_api_session_info_free(info);
   info = 0;
   assert(fs_state(ctx, op_a) == LFTP_API_FS_RUNNING);
   assert(fs_state(ctx, op_b) == LFTP_API_FS_RUNNING);
   assert(fs_state(ctx, op_f) == LFTP_API_FS_RUNNING);

   // login
   assert(lftp_api_session_login(ctx, a, "v", "pw2", 0, &info) == LFTP_API_OK);
   lftp_api_session_info_free(info);
   info = 0;
   assert(fs_state(ctx, op_a) == LFTP_API_FS_CANCELLED);
   assert(fs_state(ctx, op_b) == LFTP_API_FS_RUNNING);
   assert(fs_state(ctx, op_f) == LFTP_API_FS_RUNNING);
   assert(lftp_api_fs_op_release(ctx, op_a) == LFTP_API_OK);

   // anonymous login
   start_list(ctx, a, 0, op_a, sizeof(op_a));
   assert(lftp_api_session_anon(ctx, a, 0, &info) == LFTP_API_OK);
   lftp_api_session_info_free(info);
   info = 0;
   assert(fs_state(ctx, op_a) == LFTP_API_FS_CANCELLED);
   assert(fs_state(ctx, op_b) == LFTP_API_FS_RUNNING);
   assert(fs_state(ctx, op_f) == LFTP_API_FS_RUNNING);
   assert(lftp_api_fs_op_release(ctx, op_a) == LFTP_API_OK);

   // close; the result of the cancelled operation stays until it is released
   start_list(ctx, a, 0, op_a, sizeof(op_a));
   assert(lftp_api_session_close(ctx, a, 1) == LFTP_API_OK);
   assert(fs_state(ctx, op_a) == LFTP_API_FS_CANCELLED);
   assert(fs_state(ctx, op_b) == LFTP_API_FS_RUNNING);
   assert(fs_state(ctx, op_f) == LFTP_API_FS_RUNNING);
   assert(lftp_api_fs_op_release(ctx, op_a) == LFTP_API_OK);

   // close into the connection pool
   assert(lftp_api_session_close(ctx, b, 0) == LFTP_API_OK);
   assert(fs_state(ctx, op_b) == LFTP_API_FS_CANCELLED);
   assert(fs_state(ctx, op_f) == LFTP_API_FS_RUNNING);
   assert(lftp_api_session_close(ctx, f, 0) == LFTP_API_OK);
   assert(fs_state(ctx, op_f) == LFTP_API_FS_CANCELLED);

   int closed = 0;
   assert(lftp_api_scache_clear(ctx, &closed) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
   assert(rmdir(root) == 0);
}

// Destroying a context frees a running and a finished operation at once.
static void test_m3_destroy_with_running_operations()
{
   char root[256];
   make_sandbox(root, sizeof(root));
   lftp_api_ctx_t *observer = lftp_api_ctx_create();
   assert(observer != 0);
   (void)lftp_api_ctx_step(observer);
   const int before = task_count(observer);

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   char f[64], a[64], done_id[64], running_id[64];
   open_file_session(ctx, root, f, sizeof(f));
   start_list(ctx, f, 0, done_id, sizeof(done_id));
   lftp_api_fs_op_t *done = wait_fs_op(ctx, done_id);
   assert(done->state == LFTP_API_FS_DONE);
   lftp_api_fs_op_free(done);
   open_url(ctx, ftp_url, a, sizeof(a));
   start_list(ctx, a, 0, running_id, sizeof(running_id));
   (void)lftp_api_ctx_step(ctx);   // the connection is under way
   assert(fs_state(ctx, running_id) == LFTP_API_FS_RUNNING);
   assert(fs_state(ctx, done_id) == LFTP_API_FS_DONE);
   assert(task_count(observer) > before);

   lftp_api_ctx_destroy(ctx);
   assert(task_count(observer) == before);   // no Step() or Schedule() ran in between
   (void)lftp_api_ctx_step(observer);
   lftp_api_ctx_destroy(observer);
   assert(rmdir(root) == 0);
}

// Run as a user for whom "ro" can be read but its entries cannot be looked at.
static int m3_unreadable_child(const char *root)
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   char sid[64], op_id[64];
   open_file_session(ctx, root, sid, sizeof(sid));
   start_list(ctx, sid, "ro", op_id, sizeof(op_id));
   lftp_api_fs_op_t *op = wait_fs_op(ctx, op_id);
   assert(op->state == LFTP_API_FS_DONE && op->entry_count == 2);
   assert(op->items_ok == 0 && op->items_failed == 2);
   lftp_api_fs_op_free(op);
   lftp_api_fs_item_error_t *errors = 0;
   size_t count = 0;
   assert(lftp_api_fs_op_errors(ctx, op_id, &errors, &count) == LFTP_API_OK);
   assert(count == 2);
   assert(!strcmp(errors[0].path, "ro/a") && !strcmp(errors[1].path, "ro/b"));
   assert(errors[0].code == LFTP_API_ERR_POLICY_DENIED && errors[0].sys_errno == EACCES);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);
   assert(lftp_api_session_close(ctx, sid, 1) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
   for(size_t i = 0; i < count; i++)
      assert(errors[i].path[0] != '\0' && errors[i].message[0] != '\0');
   lftp_api_fs_item_error_array_free(errors, count);
   return 0;
}

// Item errors through C. The gates run as root, which can read anything, so the
// listing runs in a second copy of this program under another user.
static void test_m3_item_errors()
{
   char root[256];
   char ro[300], a[320], b[320];
   make_sandbox(root, sizeof(root));
   join_path(ro, sizeof(ro), root, "ro");
   join_path(a, sizeof(a), ro, "a");
   join_path(b, sizeof(b), ro, "b");
   assert(mkdir(ro, 0700) == 0);
   make_file(a, "");
   make_file(b, "");
   assert(chmod(root, 0755) == 0);
   assert(chmod(ro, 0444) == 0);

   pid_t pid = fork();
   assert(pid >= 0);
   if(pid == 0) {
      if(getuid() == 0 && (setgid(65534) != 0 || setuid(65534) != 0))
         _exit(3);
      // a fresh image: the sanitizers check it for leaks when it returns
      char mode[] = "--unreadable";
      char *const args[] = { self_path, mode, root, 0 };
      execv(self_path, args);
      _exit(2);
   }
   int status = 0;
   assert(waitpid(pid, &status, 0) == pid);
   assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);

   assert(chmod(ro, 0700) == 0);
   assert(unlink(a) == 0 && unlink(b) == 0 && rmdir(ro) == 0 && rmdir(root) == 0);
}

// The guards every start call has: a NULL argument is refused without sealing, the
// output is zeroed, and a call that reaches the service seals also when refused there.
template<typename P>
static void check_start_guards(lftp_api_err_t (*start)(lftp_api_ctx_t *, const char *, const P *,
                                                       lftp_api_fs_op_t **))
{
   P params;
   memset(&params, 0, sizeof(params));
   static lftp_api_fs_op_t dummy;
   lftp_api_fs_op_t *op = &dummy;
   assert(start(0, "s1", &params, &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0);

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   op = &dummy;
   assert(start(ctx, "s1", 0, &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   op = &dummy;
   assert(start(ctx, 0, &params, &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(start(ctx, "s1", &params, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(!is_sealed(ctx));
   op = &dummy;
   assert(start(ctx, "", &params, &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0 && is_sealed(ctx));   // an empty session id is not NULL
   lftp_api_ctx_destroy(ctx);
}

// Nothing was started: the context holds no operation.
static void check_no_operation(lftp_api_ctx_t *ctx)
{
   lftp_api_fs_op_t *ops = 0;
   size_t count = 7;
   assert(lftp_api_fs_op_list(ctx, &ops, &count) == LFTP_API_OK);
   assert(ops == 0 && count == 0);
}

// A started operation: waits for DONE, returns its record and keeps its id.
static lftp_api_fs_op_t *finish_op(lftp_api_ctx_t *ctx, lftp_api_fs_op_t *started, char *op_id, size_t size)
{
   assert(started != 0 && started->state == LFTP_API_FS_RUNNING);
   copy_text(op_id, size, started->op_id);
   lftp_api_fs_op_free(started);
   lftp_api_fs_op_t *op = wait_fs_op(ctx, op_id);
   assert(op->state == LFTP_API_FS_DONE);
   return op;
}

// The entries of an operation are exactly `paths`, in this order.
static void check_paths(lftp_api_ctx_t *ctx, const char *op_id, const char *const *paths, size_t expected)
{
   lftp_api_fs_entry_t *entries = 0;
   size_t count = 0;
   assert(lftp_api_fs_op_entries(ctx, op_id, 0, 0, &entries, &count) == LFTP_API_OK);
   assert(count == expected);
   for(size_t i = 0; i < count; i++) {
      check_entry_text(&entries[i]);
      assert(!strcmp(entries[i].path, paths[i]));
   }
   lftp_api_fs_entry_array_free(entries, count);
}

// A C caller can store any int in an enum field; C++ code may not, so copy the bytes.
static void set_glob_type(lftp_api_fs_glob_params_t *p, int value)
{
   static_assert(sizeof(p->type) == sizeof(value), "the enum is an int");
   memcpy(&p->type, &value, sizeof(value));
}

// find, du and glob through the C ABI.
static void test_m3_tree_operations()
{
   check_start_guards(lftp_api_fs_find);
   check_start_guards(lftp_api_fs_du);
   check_start_guards(lftp_api_fs_glob);

   char root[256];
   char a_txt[300], dir[300], inner[320], skip[320], sub[320], deep[340];
   make_sandbox(root, sizeof(root));
   join_path(a_txt, sizeof(a_txt), root, "a.txt");
   join_path(dir, sizeof(dir), root, "dir");
   join_path(inner, sizeof(inner), dir, "inner");
   join_path(skip, sizeof(skip), dir, "skip.log");
   join_path(sub, sizeof(sub), dir, "sub");
   join_path(deep, sizeof(deep), sub, "deep");
   make_file(a_txt, "hello");
   assert(mkdir(dir, 0700) == 0 && mkdir(sub, 0700) == 0);
   make_file(inner, "xy");
   make_file(skip, "log");
   make_file(deep, "deep");

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   char sid[64], op_id[64];
   open_file_session(ctx, root, sid, sizeof(sid));
   lftp_api_fs_op_t *started = 0;

   // find
   lftp_api_fs_find_params_t find;
   memset(&find, 0, sizeof(find));
   find.path = "dir";
   assert(lftp_api_fs_find(ctx, sid, &find, &started) == LFTP_API_OK);
   assert(started->kind == LFTP_API_FS_FIND && !strcmp(started->session_id, sid));
   lftp_api_fs_op_t *op = finish_op(ctx, started, op_id, sizeof(op_id));
   assert(op->entry_count == 5 && op->truncated == 0 && op->items_failed == 0);
   lftp_api_fs_op_free(op);
   static const char *const found[] = { "dir", "dir/inner", "dir/skip.log", "dir/sub", "dir/sub/deep" };
   check_paths(ctx, op_id, found, 5);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);

   // a depth above 32 bits is not cut down to one below (where long holds one)
   find.limit_depth = 1;
#if LONG_MAX > 0x7fffffffL
   find.max_depth = 4294967296L;
   assert(lftp_api_fs_find(ctx, sid, &find, &started) == LFTP_API_OK);
   lftp_api_fs_op_free(finish_op(ctx, started, op_id, sizeof(op_id)));
   check_paths(ctx, op_id, found, 5);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);
#endif
   find.max_depth = 0;
   assert(lftp_api_fs_find(ctx, sid, &find, &started) == LFTP_API_OK);
   lftp_api_fs_op_free(finish_op(ctx, started, op_id, sizeof(op_id)));
   check_paths(ctx, op_id, found, 1);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);

   // du with an excluded name: a directory after what it holds
   const char *globs[] = { "*.log", "nothing" };
   lftp_api_fs_du_params_t du;
   memset(&du, 0, sizeof(du));
   du.path = "dir";
   du.exclude_globs = globs;
   du.exclude_count = 2;
   assert(lftp_api_fs_du(ctx, sid, &du, &started) == LFTP_API_OK);
   assert(started->kind == LFTP_API_FS_DU);
   op = finish_op(ctx, started, op_id, sizeof(op_id));
   assert(op->byte_count == 6 && op->entry_count == 2);
   lftp_api_fs_op_free(op);
   lftp_api_fs_entry_t *entries = 0;
   size_t count = 0;
   assert(lftp_api_fs_op_entries(ctx, op_id, 0, 0, &entries, &count) == LFTP_API_OK);
   assert(count == 2);
   assert(!strcmp(entries[0].path, "dir/sub") && entries[0].size == 4 && entries[0].du_files == 1);
   assert(!strcmp(entries[1].path, "dir") && entries[1].size == 6 && entries[1].du_files == 2);
   lftp_api_fs_entry_array_free(entries, count);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);

   // 64-bit sizes: two files rounded up to 5 GiB each
   du.block_size = big_size;
   assert(lftp_api_fs_du(ctx, sid, &du, &started) == LFTP_API_OK);
   op = finish_op(ctx, started, op_id, sizeof(op_id));
   assert(op->byte_count == 2 * big_size);
   lftp_api_fs_op_free(op);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);
   du.block_size = 0;

   // glob
   lftp_api_fs_glob_params_t glob;
   memset(&glob, 0, sizeof(glob));
   glob.pattern = "dir/*";
   assert(lftp_api_fs_glob(ctx, sid, &glob, &started) == LFTP_API_OK);
   assert(started->kind == LFTP_API_FS_GLOB);
   lftp_api_fs_op_free(finish_op(ctx, started, op_id, sizeof(op_id)));
   static const char *const matched[] = { "dir/inner", "dir/skip.log", "dir/sub" };
   check_paths(ctx, op_id, matched, 3);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);
   glob.type = LFTP_API_FS_GLOB_DIRS;
   assert(lftp_api_fs_glob(ctx, sid, &glob, &started) == LFTP_API_OK);
   lftp_api_fs_op_free(finish_op(ctx, started, op_id, sizeof(op_id)));
   check_paths(ctx, op_id, matched + 2, 1);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);

   // values that C cannot be trusted with: refused, and nothing is started
   static const int bad_types[] = { 3, 100, -1 };
   for(int i = 0; i < 3; i++) {
      set_glob_type(&glob, bad_types[i]);
      started = 0;
      assert(lftp_api_fs_glob(ctx, sid, &glob, &started) == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(started == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   }
   glob.type = LFTP_API_FS_GLOB_ANY;
   glob.pattern = 0;
   assert(lftp_api_fs_glob(ctx, sid, &glob, &started) == LFTP_API_ERR_INVALID_ARGUMENT);
   glob.pattern = "";
   assert(lftp_api_fs_glob(ctx, sid, &glob, &started) == LFTP_API_ERR_INVALID_ARGUMENT);

   const char *with_null[] = { "*.log", 0 };
   du.exclude_globs = with_null;
   du.exclude_count = 2;
   assert(lftp_api_fs_du(ctx, sid, &du, &started) == LFTP_API_ERR_INVALID_ARGUMENT);
   du.exclude_globs = 0;
   du.exclude_count = 1;
   assert(lftp_api_fs_du(ctx, sid, &du, &started) == LFTP_API_ERR_INVALID_ARGUMENT);
   static const char *many[1001];
   for(int i = 0; i < 1001; i++)
      many[i] = "x";
   du.exclude_globs = many;
   du.exclude_count = 1001;
   assert(lftp_api_fs_du(ctx, sid, &du, &started) == LFTP_API_ERR_INVALID_ARGUMENT);
   du.exclude_count = ~static_cast<size_t>(0);
   assert(lftp_api_fs_du(ctx, sid, &du, &started) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(started == 0);
   check_no_operation(ctx);

   lftp_api_ctx_destroy(ctx);
   assert(unlink(deep) == 0 && rmdir(sub) == 0 && unlink(skip) == 0 && unlink(inner) == 0);
   assert(rmdir(dir) == 0 && unlink(a_txt) == 0 && rmdir(root) == 0);
}

// Every name below `dir` with what a change would alter, in a fixed order.
static void snapshot(const char *dir, char *out, size_t size)
{
   struct dirent **names = 0;
   int n = scandir(dir, &names, 0, alphasort);
   assert(n >= 0);
   for(int i = 0; i < n; i++) {
      const char *name = names[i]->d_name;
      if(strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
         char path[400];
         join_path(path, sizeof(path), dir, name);
         struct stat st;
         assert(lstat(path, &st) == 0);
         const size_t used = strlen(out);
         const int w = snprintf(out + used, size - used, "%s %o %llu %llu %lld.%09ld\n", path,
                                static_cast<unsigned>(st.st_mode), static_cast<unsigned long long>(st.st_size),
                                static_cast<unsigned long long>(st.st_ino),
                                static_cast<long long>(st.st_mtim.tv_sec), static_cast<long>(st.st_mtim.tv_nsec));
         assert(w > 0 && static_cast<size_t>(w) < size - used);
         if(S_ISDIR(st.st_mode))
            snapshot(path, out, size);
      }
      free(names[i]);
   }
   free(static_cast<void *>(names));
}

// A start call that is refused: no record and a message.
template<typename P>
static void check_refused(lftp_api_ctx_t *ctx, const char *sid,
                          lftp_api_err_t (*start)(lftp_api_ctx_t *, const char *, const P *, lftp_api_fs_op_t **),
                          const P &params)
{
   static lftp_api_fs_op_t dummy;
   lftp_api_fs_op_t *op = &dummy;
   assert(start(ctx, sid, &params, &op) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(op == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
}

// The values of a path list that C cannot be trusted with.
template<typename P>
static void check_bad_lists(lftp_api_ctx_t *ctx, const char *sid,
                            lftp_api_err_t (*start)(lftp_api_ctx_t *, const char *, const P *, lftp_api_fs_op_t **),
                            P params, const char *const *P::*list, size_t P::*count)
{
   static const char *const one[] = { "a.txt" };
   static const char *const with_null[] = { "a.txt", 0 };
   static const char *many[1001];
   for(int i = 0; i < 1001; i++)
      many[i] = "a.txt";
   const struct { const char *const *paths; size_t n; } bad[] = {
      { 0, 2 }, { with_null, 2 }, { one, 0 }, { many, 1001 }, { one, ~static_cast<size_t>(0) }
   };
   for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
      params.*list = bad[i].paths;
      params.*count = bad[i].n;
      check_refused(ctx, sid, start, params);
   }
}

// A small tree for the tests of refusals: "a.txt" and "dir/inner".
static void make_small_tree(char *root, size_t size)
{
   char a_txt[300], dir[300], inner[320];
   make_sandbox(root, size);
   join_path(a_txt, sizeof(a_txt), root, "a.txt");
   join_path(dir, sizeof(dir), root, "dir");
   join_path(inner, sizeof(inner), dir, "inner");
   make_file(a_txt, "hello");
   assert(mkdir(dir, 0700) == 0);
   make_file(inner, "xy");
}

static void remove_small_tree(const char *root)
{
   char a_txt[300], dir[300], inner[320];
   join_path(a_txt, sizeof(a_txt), root, "a.txt");
   join_path(dir, sizeof(dir), root, "dir");
   join_path(inner, sizeof(inner), dir, "inner");
   assert(unlink(inner) == 0 && rmdir(dir) == 0 && unlink(a_txt) == 0 && rmdir(root) == 0);
}

// cat, op_read and the changes: NULL arguments and values that are out of range.
static void test_m3_mutation_null_guards()
{
   check_start_guards(lftp_api_fs_cat);
   check_start_guards(lftp_api_fs_mkdir);
   check_start_guards(lftp_api_fs_rmdir);
   check_start_guards(lftp_api_fs_rm);
   check_start_guards(lftp_api_fs_mv);
   check_start_guards(lftp_api_fs_mmv);
   check_start_guards(lftp_api_fs_ln);
   check_start_guards(lftp_api_fs_chmod);

   static char dummy_data;
   void *data = &dummy_data;
   size_t size = 7;
   assert(lftp_api_fs_op_read(0, "f1", 0, 0, &data, &size) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(data == 0 && size == 0);

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   size = 7;
   assert(lftp_api_fs_op_read(ctx, "f1", 0, 0, 0, &size) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(size == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   data = &dummy_data;
   assert(lftp_api_fs_op_read(ctx, "f1", 0, 0, &data, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(data == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   data = &dummy_data;
   size = 7;
   assert(lftp_api_fs_op_read(ctx, 0, 0, 0, &data, &size) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(data == 0 && size == 0);
   data = &dummy_data;
   size = 7;
   assert(lftp_api_fs_op_read(ctx, "f999", 0, 0, &data, &size) == LFTP_API_ERR_NOT_FOUND);
   assert(data == 0 && size == 0);
   lftp_api_fs_data_free(0);
   assert(!is_sealed(ctx));   // neither reading nor freeing seals

   char root[256];
   make_small_tree(root, sizeof(root));
   set_local_root(ctx, root);
   char sid[64];
   open_file_session(ctx, root, sid, sizeof(sid));
   static char before[4096], after[4096];
   before[0] = after[0] = '\0';
   snapshot(root, before, sizeof(before));

   static const char *const one[] = { "a.txt" };
   lftp_api_fs_paths_params_t paths;
   memset(&paths, 0, sizeof(paths));
   check_bad_lists(ctx, sid, lftp_api_fs_mkdir, paths, &lftp_api_fs_paths_params_t::paths,
                   &lftp_api_fs_paths_params_t::path_count);
   check_bad_lists(ctx, sid, lftp_api_fs_rmdir, paths, &lftp_api_fs_paths_params_t::paths,
                   &lftp_api_fs_paths_params_t::path_count);
   lftp_api_fs_rm_params_t rm;
   lftp_api_fs_chmod_params_t chmod_p;
   for(int flags = 0; flags < 4; flags++) {
      memset(&rm, 0, sizeof(rm));
      rm.patterns = flags & 1;
      rm.recursive = (flags >> 1) & 1;
      check_bad_lists(ctx, sid, lftp_api_fs_rm, rm, &lftp_api_fs_rm_params_t::paths,
                      &lftp_api_fs_rm_params_t::path_count);
   }
   for(int recursive = 0; recursive < 2; recursive++) {
      memset(&chmod_p, 0, sizeof(chmod_p));
      chmod_p.mode = "600";
      chmod_p.recursive = recursive;
      check_bad_lists(ctx, sid, lftp_api_fs_chmod, chmod_p, &lftp_api_fs_chmod_params_t::paths,
                      &lftp_api_fs_chmod_params_t::path_count);
      chmod_p.paths = one;
      chmod_p.path_count = 1;
      chmod_p.mode = 0;
      check_refused(ctx, sid, lftp_api_fs_chmod, chmod_p);
   }
   lftp_api_fs_mmv_params_t mmv;
   memset(&mmv, 0, sizeof(mmv));
   mmv.dest_dir = "dir";
   check_bad_lists(ctx, sid, lftp_api_fs_mmv, mmv, &lftp_api_fs_mmv_params_t::patterns,
                   &lftp_api_fs_mmv_params_t::pattern_count);
   mmv.patterns = one;
   mmv.pattern_count = 1;
   mmv.dest_dir = 0;
   check_refused(ctx, sid, lftp_api_fs_mmv, mmv);

   lftp_api_fs_mv_params_t mv;
   memset(&mv, 0, sizeof(mv));
   mv.from = "a.txt";
   check_refused(ctx, sid, lftp_api_fs_mv, mv);
   mv.from = 0;
   mv.to = "new";
   check_refused(ctx, sid, lftp_api_fs_mv, mv);
   lftp_api_fs_ln_params_t ln;
   memset(&ln, 0, sizeof(ln));
   ln.target = "a.txt";
   check_refused(ctx, sid, lftp_api_fs_ln, ln);
   ln.target = 0;
   ln.link_path = "new";
   check_refused(ctx, sid, lftp_api_fs_ln, ln);
   lftp_api_fs_cat_params_t cat;
   memset(&cat, 0, sizeof(cat));
   check_refused(ctx, sid, lftp_api_fs_cat, cat);

   check_no_operation(ctx);
   snapshot(root, after, sizeof(after));
   assert(!strcmp(before, after));
   lftp_api_ctx_destroy(ctx);
   remove_small_tree(root);
}

// Runs a started operation to its end and drops it; the record must say `state`.
static void end_change(lftp_api_ctx_t *ctx, lftp_api_fs_op_t *started, lftp_api_fs_op_kind_t kind,
                       lftp_api_fs_op_state_t state, long items_ok)
{
   assert(started != 0 && started->kind == kind);
   char op_id[64];
   copy_text(op_id, sizeof(op_id), started->op_id);
   lftp_api_fs_op_free(started);
   lftp_api_fs_op_t *op = wait_fs_op(ctx, op_id);
   assert(op->state == state && op->items_ok == items_ok);
   assert((op->items_failed == 0) == (state == LFTP_API_FS_DONE));
   lftp_api_fs_op_free(op);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);
}

template<typename P>
static void run_change(lftp_api_ctx_t *ctx, const char *sid,
                       lftp_api_err_t (*start)(lftp_api_ctx_t *, const char *, const P *, lftp_api_fs_op_t **),
                       const P &params, lftp_api_fs_op_kind_t kind, lftp_api_fs_op_state_t state, long items_ok)
{
   lftp_api_fs_op_t *op = 0;
   assert(start(ctx, sid, &params, &op) == LFTP_API_OK);
   end_change(ctx, op, kind, state, items_ok);
}

// Every change with nothing but zeroes, and with only one operand: nothing changes.
static void test_m3_zeroed_params_are_harmless()
{
   char root[256];
   make_small_tree(root, sizeof(root));
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   char sid[64];
   open_file_session(ctx, root, sid, sizeof(sid));
   static char before[4096], after[4096];
   before[0] = after[0] = '\0';
   snapshot(root, before, sizeof(before));

   lftp_api_fs_paths_params_t paths;
   lftp_api_fs_rm_params_t rm;
   lftp_api_fs_mv_params_t mv;
   lftp_api_fs_mmv_params_t mmv;
   lftp_api_fs_ln_params_t ln;
   lftp_api_fs_chmod_params_t chmod_p;
   memset(&paths, 0, sizeof(paths));
   memset(&rm, 0, sizeof(rm));
   memset(&mv, 0, sizeof(mv));
   memset(&mmv, 0, sizeof(mmv));
   memset(&ln, 0, sizeof(ln));
   memset(&chmod_p, 0, sizeof(chmod_p));
   check_refused(ctx, sid, lftp_api_fs_mkdir, paths);
   check_refused(ctx, sid, lftp_api_fs_rmdir, paths);
   check_refused(ctx, sid, lftp_api_fs_rm, rm);
   check_refused(ctx, sid, lftp_api_fs_mv, mv);
   check_refused(ctx, sid, lftp_api_fs_mmv, mmv);
   check_refused(ctx, sid, lftp_api_fs_ln, ln);
   check_refused(ctx, sid, lftp_api_fs_chmod, chmod_p);
   check_no_operation(ctx);

   // one operand list and nothing else: a directory that exists and is not empty
   static const char *const dir[] = { "dir" };
   paths.paths = dir;
   paths.path_count = 1;
   run_change(ctx, sid, lftp_api_fs_mkdir, paths, LFTP_API_FS_MKDIR, LFTP_API_FS_FAILED, 0);
   run_change(ctx, sid, lftp_api_fs_rmdir, paths, LFTP_API_FS_RMDIR, LFTP_API_FS_FAILED, 0);
   rm.paths = dir;
   rm.path_count = 1;
   run_change(ctx, sid, lftp_api_fs_rm, rm, LFTP_API_FS_RM, LFTP_API_FS_FAILED, 0);
   chmod_p.paths = dir;
   chmod_p.path_count = 1;
   check_refused(ctx, sid, lftp_api_fs_chmod, chmod_p);
   mmv.patterns = dir;
   mmv.pattern_count = 1;
   check_refused(ctx, sid, lftp_api_fs_mmv, mmv);
   mv.from = "a.txt";
   check_refused(ctx, sid, lftp_api_fs_mv, mv);
   ln.target = "a.txt";
   check_refused(ctx, sid, lftp_api_fs_ln, ln);
   ln.target = 0;
   ln.link_path = "a.txt";
   check_refused(ctx, sid, lftp_api_fs_ln, ln);

   snapshot(root, after, sizeof(after));
   assert(!strcmp(before, after));
   lftp_api_ctx_destroy(ctx);
   remove_small_tree(root);
}

static const char nul_bytes[] = "one\0two\0\nthree";
static const size_t nul_size = sizeof(nul_bytes) - 1;
static const long long above_32_bits = 4294967296LL;

static void write_bytes(const char *path, const char *bytes, size_t n)
{
   int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
   assert(fd >= 0);
   assert(write(fd, bytes, n) == static_cast<ssize_t>(n));
   assert(close(fd) == 0);
}

static int missing(const char *path)
{
   struct stat st;
   return lstat(path, &st) != 0 && errno == ENOENT;
}

// The file holds exactly these bytes.
static int holds(const char *path, const char *bytes, size_t n)
{
   char buf[256];
   int fd = open(path, O_RDONLY);
   if(fd < 0)
      return 0;
   const ssize_t got = read(fd, buf, sizeof(buf));
   assert(close(fd) == 0);
   return got == static_cast<ssize_t>(n) && !memcmp(buf, bytes, n);
}

// One op_read that succeeds with exactly these bytes and a NUL after them.
static void check_read(lftp_api_ctx_t *ctx, const char *op_id, long long offset, long long max_bytes,
                       const char *bytes, size_t n)
{
   void *data = 0;
   size_t size = 7;
   assert(lftp_api_fs_op_read(ctx, op_id, offset, max_bytes, &data, &size) == LFTP_API_OK);
   assert(data != 0 && size == n);
   assert(!memcmp(data, bytes, n) && static_cast<char *>(data)[n] == '\0');
   lftp_api_fs_data_free(data);
}

// Starts a cat and waits for its end; the record is returned and its id kept.
static lftp_api_fs_op_t *run_cat_op(lftp_api_ctx_t *ctx, const char *sid, const lftp_api_fs_cat_params_t &params,
                                    char *op_id, size_t size)
{
   lftp_api_fs_op_t *op = 0;
   assert(lftp_api_fs_cat(ctx, sid, &params, &op) == LFTP_API_OK);
   assert(op->kind == LFTP_API_FS_CAT && op->state == LFTP_API_FS_RUNNING);
   copy_text(op_id, size, op->op_id);
   lftp_api_fs_op_free(op);
   return wait_fs_op(ctx, op_id);
}

static void test_m3_cat_and_mutations()
{
   // base/root is the allowed directory; base/sentinel and base/outside/kept are not
   char base[256], root[300], sentinel[300], outside[300], kept[320];
   char tree[320], a[340], b[360], data_path[360], soft[360], hard[340], moved[340], other[340];
   make_sandbox(base, sizeof(base));
   join_path(root, sizeof(root), base, "root");
   join_path(sentinel, sizeof(sentinel), base, "sentinel");
   join_path(outside, sizeof(outside), base, "outside");
   join_path(kept, sizeof(kept), outside, "kept");
   join_path(tree, sizeof(tree), root, "tree");
   join_path(a, sizeof(a), tree, "a");
   join_path(b, sizeof(b), a, "b");
   join_path(data_path, sizeof(data_path), a, "data");
   join_path(soft, sizeof(soft), a, "soft");
   join_path(hard, sizeof(hard), tree, "hard");
   join_path(moved, sizeof(moved), tree, "moved");
   join_path(other, sizeof(other), tree, "other");
   assert(mkdir(root, 0700) == 0 && mkdir(outside, 0700) == 0);
   make_file(sentinel, "sentinel");
   make_file(kept, "kept");
   struct stat st, st2;

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   char sid[64];
   open_file_session(ctx, root, sid, sizeof(sid));

   // mkdir with parents
   static const char *const deep[] = { "tree/a/b" };
   lftp_api_fs_paths_params_t paths;
   memset(&paths, 0, sizeof(paths));
   paths.paths = deep;
   paths.path_count = 1;
   paths.parents = 1;
   run_change(ctx, sid, lftp_api_fs_mkdir, paths, LFTP_API_FS_MKDIR, LFTP_API_FS_DONE, 1);
   assert(stat(b, &st) == 0 && S_ISDIR(st.st_mode));
   write_bytes(data_path, nul_bytes, nul_size);

   // ln, symbolic and hard
   lftp_api_fs_ln_params_t ln;
   memset(&ln, 0, sizeof(ln));
   ln.target = "data";
   ln.link_path = "tree/a/soft";
   ln.symbolic = 1;
   run_change(ctx, sid, lftp_api_fs_ln, ln, LFTP_API_FS_LN, LFTP_API_FS_DONE, 1);
   char target[64];
   const ssize_t len = readlink(soft, target, sizeof(target));
   assert(len == 4 && !memcmp(target, "data", 4));
   ln.target = "tree/a/data";
   ln.link_path = "tree/hard";
   ln.symbolic = 0;
   run_change(ctx, sid, lftp_api_fs_ln, ln, LFTP_API_FS_LN, LFTP_API_FS_DONE, 1);
   assert(stat(data_path, &st) == 0 && lstat(hard, &st2) == 0 && st.st_ino == st2.st_ino);

   // chmod
   static const char *const data_file[] = { "tree/a/data" };
   lftp_api_fs_chmod_params_t mode;
   memset(&mode, 0, sizeof(mode));
   mode.paths = data_file;
   mode.path_count = 1;
   mode.mode = "640";
   run_change(ctx, sid, lftp_api_fs_chmod, mode, LFTP_API_FS_CHMOD, LFTP_API_FS_DONE, 1);
   assert(stat(data_path, &st) == 0 && (st.st_mode & 07777) == 0640);
   mode.mode = "u+x,o+r";
   run_change(ctx, sid, lftp_api_fs_chmod, mode, LFTP_API_FS_CHMOD, LFTP_API_FS_DONE, 1);
   assert(stat(data_path, &st) == 0 && (st.st_mode & 07777) == 0744);

   // cat: the bytes come back whole, NULs included
   lftp_api_fs_cat_params_t cat;
   memset(&cat, 0, sizeof(cat));
   cat.path = "tree/a/data";
   lftp_api_fs_op_t *op = 0;
   assert(lftp_api_fs_cat(ctx, sid, &cat, &op) == LFTP_API_OK);
   char cat_id[64];
   copy_text(cat_id, sizeof(cat_id), op->op_id);
   lftp_api_fs_op_free(op);
   check_read(ctx, cat_id, 0, 0, "", 0);   // nothing received yet: empty, not NULL
   op = wait_fs_op(ctx, cat_id);
   assert(op->state == LFTP_API_FS_DONE && op->byte_count == static_cast<long long>(nul_size));
   lftp_api_fs_op_free(op);
   check_read(ctx, cat_id, 0, 0, nul_bytes, nul_size);
   check_read(ctx, cat_id, 4, 3, "two", 3);
   check_read(ctx, cat_id, 4, 0, nul_bytes + 4, nul_size - 4);
   check_read(ctx, cat_id, static_cast<long long>(nul_size), 0, "", 0);
   // offsets and lengths above 32 bits are not cut down
   check_read(ctx, cat_id, above_32_bits + 4, 0, "", 0);
   check_read(ctx, cat_id, 0, above_32_bits + 3, nul_bytes, nul_size);
   check_read(ctx, cat_id, 4, LLONG_MAX, nul_bytes + 4, nul_size - 4);
   static char dummy_data;
   void *bytes = &dummy_data;
   size_t size = 7;
   assert(lftp_api_fs_op_read(ctx, cat_id, -1, 0, &bytes, &size) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(bytes == 0 && size == 0);
   bytes = &dummy_data;
   size = 7;
   assert(lftp_api_fs_op_read(ctx, cat_id, 0, -1, &bytes, &size) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(bytes == 0 && size == 0);
   // a copy that outlives the operation and the context
   void *whole = 0;
   size_t whole_size = 0;
   assert(lftp_api_fs_op_read(ctx, cat_id, 0, 0, &whole, &whole_size) == LFTP_API_OK);
   assert(lftp_api_fs_op_release(ctx, cat_id) == LFTP_API_OK);
   bytes = &dummy_data;
   size = 7;
   assert(lftp_api_fs_op_read(ctx, cat_id, 0, 0, &bytes, &size) == LFTP_API_ERR_NOT_FOUND);
   assert(bytes == 0 && size == 0);

   // limits of a cat
   char op_id[64];
   cat.offset = above_32_bits;
   op = run_cat_op(ctx, sid, cat, op_id, sizeof(op_id));
   assert(op->state == LFTP_API_FS_DONE && op->byte_count == 0);
   lftp_api_fs_op_free(op);
   check_read(ctx, op_id, 0, 0, "", 0);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);
   cat.offset = 0;
   cat.max_bytes = above_32_bits + 4;
   op = 0;
   assert(lftp_api_fs_cat(ctx, sid, &cat, &op) == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
   assert(op == 0);
   cat.max_bytes = 3;
   op = run_cat_op(ctx, sid, cat, op_id, sizeof(op_id));
   assert(op->state == LFTP_API_FS_FAILED && op->error_code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
   lftp_api_fs_op_free(op);
   check_read(ctx, op_id, 0, 0, "", 0);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);
   cat.allow_truncate = 1;
   op = run_cat_op(ctx, sid, cat, op_id, sizeof(op_id));
   assert(op->state == LFTP_API_FS_DONE && op->truncated == LFTP_API_FS_TRUNC_BYTES && op->byte_count == 3);
   lftp_api_fs_op_free(op);
   check_read(ctx, op_id, 0, 0, "one", 3);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);

   // mv; an existing target only with overwrite
   lftp_api_fs_mv_params_t mv;
   memset(&mv, 0, sizeof(mv));
   mv.from = "tree/a/data";
   mv.to = "tree/moved";
   run_change(ctx, sid, lftp_api_fs_mv, mv, LFTP_API_FS_MV, LFTP_API_FS_DONE, 1);
   assert(missing(data_path) && holds(moved, nul_bytes, nul_size));
   make_file(other, "other");
   mv.from = "tree/moved";
   mv.to = "tree/other";
   run_change(ctx, sid, lftp_api_fs_mv, mv, LFTP_API_FS_MV, LFTP_API_FS_FAILED, 0);
   assert(holds(moved, nul_bytes, nul_size) && holds(other, "other", 5));
   mv.overwrite = 1;
   run_change(ctx, sid, lftp_api_fs_mv, mv, LFTP_API_FS_MV, LFTP_API_FS_DONE, 1);
   assert(missing(moved) && holds(other, nul_bytes, nul_size));

   // mmv
   char x1[360], x2[360], x1_in[380], x2_in[380];
   join_path(x1, sizeof(x1), a, "x1");
   join_path(x2, sizeof(x2), a, "x2");
   join_path(x1_in, sizeof(x1_in), b, "x1");
   join_path(x2_in, sizeof(x2_in), b, "x2");
   make_file(x1, "1");
   make_file(x2, "2");
   static const char *const x_pattern[] = { "tree/a/x?" };
   lftp_api_fs_mmv_params_t mmv;
   memset(&mmv, 0, sizeof(mmv));
   mmv.patterns = x_pattern;
   mmv.pattern_count = 1;
   mmv.dest_dir = "tree/a/b";
   run_change(ctx, sid, lftp_api_fs_mmv, mmv, LFTP_API_FS_MMV, LFTP_API_FS_DONE, 2);
   assert(missing(x1) && missing(x2) && holds(x1_in, "1", 1) && holds(x2_in, "2", 1));

   // rm with patterns, and of one file
   char y[380], z[380];
   join_path(y, sizeof(y), b, "y.tmp");
   join_path(z, sizeof(z), b, "z.tmp");
   make_file(y, "");
   make_file(z, "");
   static const char *const tmp_pattern[] = { "tree/a/b/*.tmp" };
   lftp_api_fs_rm_params_t rm;
   memset(&rm, 0, sizeof(rm));
   rm.paths = tmp_pattern;
   rm.path_count = 1;
   rm.patterns = 1;
   run_change(ctx, sid, lftp_api_fs_rm, rm, LFTP_API_FS_RM, LFTP_API_FS_DONE, 2);
   assert(missing(y) && missing(z) && holds(x1_in, "1", 1));
   static const char *const one_file[] = { "tree/a/b/x1" };
   rm.paths = one_file;
   rm.patterns = 0;
   run_change(ctx, sid, lftp_api_fs_rm, rm, LFTP_API_FS_RM, LFTP_API_FS_DONE, 1);
   assert(missing(x1_in) && holds(x2_in, "2", 1));

   // recursive rm removes links that lead out, and never what they point to
   char to_file[340], to_dir[340];
   join_path(to_file, sizeof(to_file), tree, "to-sentinel");
   join_path(to_dir, sizeof(to_dir), tree, "to-outside");
   assert(symlink(sentinel, to_file) == 0 && symlink(outside, to_dir) == 0);
   static const char *const tree_path[] = { "tree" };
   rm.paths = tree_path;
   rm.recursive = 1;
   lftp_api_fs_op_t *started = 0;
   assert(lftp_api_fs_rm(ctx, sid, &rm, &started) == LFTP_API_OK);
   copy_text(op_id, sizeof(op_id), started->op_id);
   lftp_api_fs_op_free(started);
   op = wait_fs_op(ctx, op_id);
   assert(op->state == LFTP_API_FS_DONE && op->items_failed == 0);
   lftp_api_fs_op_free(op);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);
   assert(missing(tree));
   assert(holds(sentinel, "sentinel", 8) && holds(kept, "kept", 4));

   // rmdir
   static const char *const empty_dir[] = { "empty" };
   char empty[320];
   join_path(empty, sizeof(empty), root, "empty");
   assert(mkdir(empty, 0700) == 0);
   memset(&paths, 0, sizeof(paths));
   paths.paths = empty_dir;
   paths.path_count = 1;
   run_change(ctx, sid, lftp_api_fs_rmdir, paths, LFTP_API_FS_RMDIR, LFTP_API_FS_DONE, 1);
   assert(missing(empty));

   lftp_api_ctx_destroy(ctx);
   assert(whole_size == nul_size && !memcmp(whole, nul_bytes, nul_size));
   assert(static_cast<char *>(whole)[nul_size] == '\0');
   lftp_api_fs_data_free(whole);
   assert(unlink(sentinel) == 0 && unlink(kept) == 0 && rmdir(outside) == 0);
   assert(rmdir(root) == 0 && rmdir(base) == 0);
}

// A cat that is still running can be read; cancelled or timed out it keeps the bytes.
static void test_m3_cat_keeps_bytes()
{
   char root[256], big[300];
   make_sandbox(root, sizeof(root));
   join_path(big, sizeof(big), root, "big");
   make_file(big, "");
   assert(truncate(big, 1 << 20) == 0);
   static char zeroes[1 << 20];

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   char sid[64];
   open_file_session(ctx, root, sid, sizeof(sid));
   lftp_api_fs_cat_params_t cat;
   memset(&cat, 0, sizeof(cat));
   cat.path = "big";
   for(int timed = 0; timed < 2; timed++) {
      cat.timeout_ms = timed ? 2000 : 0;
      lftp_api_fs_op_t *op = 0;
      assert(lftp_api_fs_cat(ctx, sid, &cat, &op) == LFTP_API_OK);
      char op_id[64];
      copy_text(op_id, sizeof(op_id), op->op_id);
      lftp_api_fs_op_free(op);
      (void)lftp_api_ctx_step(ctx);   // one step reads a part only
      assert(lftp_api_fs_op_get(ctx, op_id, &op) == LFTP_API_OK);
      assert(op->state == LFTP_API_FS_RUNNING && op->byte_count > 0 && op->byte_count < (1 << 20));
      const size_t held = static_cast<size_t>(op->byte_count);
      lftp_api_fs_op_free(op);
      check_read(ctx, op_id, 0, 0, zeroes, held);
      if(timed) {
         usleep(2100000);
         (void)lftp_api_ctx_step(ctx);
      } else {
         assert(lftp_api_fs_op_cancel(ctx, op_id) == LFTP_API_OK);
      }
      assert(lftp_api_fs_op_get(ctx, op_id, &op) == LFTP_API_OK);
      if(timed)
         assert(op->state == LFTP_API_FS_FAILED && op->error_code == LFTP_API_ERR_TIMEOUT);
      else
         assert(op->state == LFTP_API_FS_CANCELLED && op->error_code == LFTP_API_OK);
      assert(op->byte_count == static_cast<long long>(held));
      lftp_api_fs_op_free(op);
      check_read(ctx, op_id, 0, 0, zeroes, held);
      assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_OK);
   }
   lftp_api_ctx_destroy(ctx);
   assert(unlink(big) == 0 && rmdir(root) == 0);
}

// An entry's path is read against the session's directory at the time it is used.
static void test_m3_entry_path_follows_cd()
{
   char root[256], a_txt[300], dir[300], inner_a[320];
   make_sandbox(root, sizeof(root));
   join_path(a_txt, sizeof(a_txt), root, "a.txt");
   join_path(dir, sizeof(dir), root, "dir");
   join_path(inner_a, sizeof(inner_a), dir, "a.txt");
   make_file(a_txt, "outer");
   assert(mkdir(dir, 0700) == 0);
   make_file(inner_a, "inner");

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   char sid[64], list_id[64], op_id[64];
   open_file_session(ctx, root, sid, sizeof(sid));
   start_list(ctx, sid, 0, list_id, sizeof(list_id));
   lftp_api_fs_op_free(wait_fs_op(ctx, list_id));
   lftp_api_session_info_t *info = 0;
   assert(lftp_api_session_cd(ctx, sid, "dir", 0, &info) == LFTP_API_OK);
   lftp_api_session_info_free(info);
   lftp_api_fs_entry_t *entries = 0;
   size_t count = 0;
   assert(lftp_api_fs_op_entries(ctx, list_id, 0, 1, &entries, &count) == LFTP_API_OK);
   assert(count == 1 && !strcmp(entries[0].path, "a.txt"));
   lftp_api_fs_cat_params_t cat;
   memset(&cat, 0, sizeof(cat));
   cat.path = entries[0].path;
   lftp_api_fs_op_free(run_cat_op(ctx, sid, cat, op_id, sizeof(op_id)));
   check_read(ctx, op_id, 0, 0, "inner", 5);   // another file than the one that was listed
   lftp_api_fs_entry_array_free(entries, count);

   // a read with an absolute path returns absolute paths, which a cd leaves alone
   start_list(ctx, sid, root, list_id, sizeof(list_id));
   lftp_api_fs_op_free(wait_fs_op(ctx, list_id));
   assert(lftp_api_fs_op_entries(ctx, list_id, 0, 1, &entries, &count) == LFTP_API_OK);
   assert(count == 1 && !strcmp(entries[0].path, a_txt));
   cat.path = entries[0].path;
   lftp_api_fs_op_free(run_cat_op(ctx, sid, cat, op_id, sizeof(op_id)));
   check_read(ctx, op_id, 0, 0, "outer", 5);
   lftp_api_fs_entry_array_free(entries, count);
   lftp_api_ctx_destroy(ctx);
   assert(unlink(inner_a) == 0 && rmdir(dir) == 0 && unlink(a_txt) == 0 && rmdir(root) == 0);
}

// A login with verify cancels when it is accepted, before the server has answered.
static void test_m3_verified_login_cancels_at_once()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   char sid[64], op_id[64];
   open_url(ctx, ftp_url, sid, sizeof(sid));
   start_list(ctx, sid, 0, op_id, sizeof(op_id));
   lftp_api_session_info_t *info = 0;
   assert(lftp_api_session_login(ctx, sid, "v", "pw2", 1, &info) == LFTP_API_OK);
   assert(info->state == LFTP_API_SESSION_VERIFYING);
   lftp_api_session_info_free(info);
   assert(fs_state(ctx, op_id) == LFTP_API_FS_CANCELLED);
   assert(lftp_api_session_close(ctx, sid, 1) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
}

// Destroying a context with every kind of operation under way, none of them ended.
static void test_m3_destroy_with_every_kind_running()
{
   lftp_api_ctx_t *observer = lftp_api_ctx_create();
   assert(observer != 0);
   (void)lftp_api_ctx_step(observer);
   const int before = task_count(observer);
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   char sid[64];
   open_url(ctx, ftp_url, sid, sizeof(sid));

   static const char *const one[] = { "a" };
   lftp_api_fs_find_params_t find;
   lftp_api_fs_du_params_t du;
   lftp_api_fs_glob_params_t glob;
   lftp_api_fs_cat_params_t cat;
   lftp_api_fs_paths_params_t paths;
   lftp_api_fs_rm_params_t rm;
   lftp_api_fs_mv_params_t mv;
   lftp_api_fs_mmv_params_t mmv;
   lftp_api_fs_ln_params_t ln;
   lftp_api_fs_chmod_params_t mode;
   memset(&find, 0, sizeof(find));
   memset(&du, 0, sizeof(du));
   memset(&glob, 0, sizeof(glob));
   memset(&cat, 0, sizeof(cat));
   memset(&paths, 0, sizeof(paths));
   memset(&rm, 0, sizeof(rm));
   memset(&mv, 0, sizeof(mv));
   memset(&mmv, 0, sizeof(mmv));
   memset(&ln, 0, sizeof(ln));
   memset(&mode, 0, sizeof(mode));
   glob.pattern = "*";
   cat.path = "a";
   paths.paths = one;
   paths.path_count = 1;
   rm.paths = one;
   rm.path_count = 1;
   mv.from = "a";
   mv.to = "b";
   mmv.patterns = one;
   mmv.pattern_count = 1;
   mmv.dest_dir = "d";
   ln.target = "a";
   ln.link_path = "b";
   mode.paths = one;
   mode.path_count = 1;
   mode.mode = "600";

   lftp_api_fs_op_t *op = 0;
#define STARTED(call) do { assert((call) == LFTP_API_OK); assert(op->state == LFTP_API_FS_RUNNING); \
      lftp_api_fs_op_free(op); op = 0; } while(0)
   STARTED(lftp_api_fs_find(ctx, sid, &find, &op));
   STARTED(lftp_api_fs_du(ctx, sid, &du, &op));
   STARTED(lftp_api_fs_glob(ctx, sid, &glob, &op));
   STARTED(lftp_api_fs_cat(ctx, sid, &cat, &op));
   STARTED(lftp_api_fs_mkdir(ctx, sid, &paths, &op));
   STARTED(lftp_api_fs_rmdir(ctx, sid, &paths, &op));
   STARTED(lftp_api_fs_rm(ctx, sid, &rm, &op));
   rm.recursive = 1;
   STARTED(lftp_api_fs_rm(ctx, sid, &rm, &op));
   STARTED(lftp_api_fs_mv(ctx, sid, &mv, &op));
   STARTED(lftp_api_fs_mmv(ctx, sid, &mmv, &op));
   STARTED(lftp_api_fs_ln(ctx, sid, &ln, &op));
   STARTED(lftp_api_fs_chmod(ctx, sid, &mode, &op));
   mode.recursive = 1;
   STARTED(lftp_api_fs_chmod(ctx, sid, &mode, &op));
#undef STARTED
   (void)lftp_api_ctx_step(ctx);   // the connections are under way
   assert(task_count(observer) > before);
   lftp_api_ctx_destroy(ctx);
   assert(task_count(observer) == before);
   (void)lftp_api_ctx_step(observer);
   lftp_api_ctx_destroy(observer);
}

// ---------------------------------------------------------------------------
// Milestone 4: jobs
// ---------------------------------------------------------------------------

static lftp_api_action_t sleep_action(long long ms)
{
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_SLEEP;
   a.params.sleep.duration_ms = ms;
   return a;
}

static lftp_api_action_t mkdir_action(const char *sid, const char *const *paths, size_t count)
{
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_MKDIR;
   a.session_id = sid;
   a.params.paths.paths = paths;
   a.params.paths.path_count = count;
   return a;
}

static const char *const one_dir[] = { "d" };

// Text fields are never NULL.
static void check_job_text(const lftp_api_job_t *j)
{
   assert(j->job_id != 0 && j->parent_id != 0 && j->type != 0 && j->label != 0);
   assert(j->session_id != 0 && j->queue_id != 0 && j->schedule_id != 0 && j->op_id != 0);
   assert(j->error_message != 0);
}

// Starts a job; the caller frees the record.
static lftp_api_job_t *start_job(lftp_api_ctx_t *ctx, const lftp_api_action_t &a)
{
   lftp_api_job_t *job = 0;
   assert(lftp_api_job_start(ctx, &a, &job) == LFTP_API_OK);
   assert(job != 0);
   check_job_text(job);
   return job;
}

static lftp_api_job_t *get_job(lftp_api_ctx_t *ctx, const char *id)
{
   lftp_api_job_t *job = 0;
   assert(lftp_api_job_get(ctx, id, &job) == LFTP_API_OK);
   assert(job != 0);
   check_job_text(job);
   return job;
}

static lftp_api_job_state_t job_state(lftp_api_ctx_t *ctx, const char *id)
{
   lftp_api_job_t *job = get_job(ctx, id);
   const lftp_api_job_state_t state = job->state;
   lftp_api_job_free(job);
   return state;
}

// Steps until the job has ended; the caller frees the result.
static lftp_api_job_t *wait_job(lftp_api_ctx_t *ctx, const char *id)
{
   for(int i = 0; i < 4000; i++) {
      lftp_api_job_t *job = get_job(ctx, id);
      if(job->state >= LFTP_API_JOB_DONE)
         return job;
      lftp_api_job_free(job);
      (void)lftp_api_ctx_step(ctx);
      usleep(1000);
   }
   assert(!"the job did not end");
   return 0;
}

// Starts a job that is expected in `state`; its id is copied to `id`.
static void start_job_id(lftp_api_ctx_t *ctx, const lftp_api_action_t &a, lftp_api_job_state_t state,
                         char *id, size_t size)
{
   lftp_api_job_t *job = start_job(ctx, a);
   assert(job->state == state);
   copy_text(id, size, job->job_id);
   lftp_api_job_free(job);
}

static void test_m4_job_null_guards_and_free_helpers()
{
   const lftp_api_action_t a = sleep_action(0);
   static lftp_api_job_t dummy_job;
   static lftp_api_fs_item_error_t dummy_error;
   lftp_api_job_t *job = &dummy_job;
   lftp_api_fs_item_error_t *errors = &dummy_error;
   size_t count = 7;

   // NULL ctx: refused, and every output is still zeroed
   assert(lftp_api_job_start(0, &a, &job) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0);
   job = &dummy_job;
   assert(lftp_api_job_get(0, "job-1", &job) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0);
   job = &dummy_job;
   assert(lftp_api_job_list(0, 0, 0, &job, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0 && count == 0);
   count = 7;
   assert(lftp_api_job_errors(0, "job-1", &errors, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(errors == 0 && count == 0);
   assert(lftp_api_job_kill(0, "job-1") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_job_suspend(0, "job-1") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_job_resume(0, "job-1") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_job_release(0, "job-1") == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);

   // NULL arguments and outputs: refused before the policy is sealed
   job = &dummy_job;
   assert(lftp_api_job_start(ctx, 0, &job) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(lftp_api_job_start(ctx, &a, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(lftp_api_job_kill(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(lftp_api_job_suspend(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_job_resume(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_job_release(ctx, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(!is_sealed(ctx));

   job = &dummy_job;
   assert(lftp_api_job_get(ctx, 0, &job) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0);
   assert(lftp_api_job_get(ctx, "job-1", 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   count = 7;
   assert(lftp_api_job_errors(ctx, 0, &errors, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(errors == 0 && count == 0);
   count = 7;
   assert(lftp_api_job_list(ctx, 0, 0, 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(count == 0);
   job = &dummy_job;
   assert(lftp_api_job_list(ctx, 0, 0, &job, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0);
   count = 7;
   assert(lftp_api_job_errors(ctx, "job-1", 0, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(count == 0);
   errors = &dummy_error;
   assert(lftp_api_job_errors(ctx, "job-1", &errors, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(errors == 0);

   // reads and release: refused ones zero their outputs, none seals
   const char *const unknown[] = { "job-999", "core-999", "" };
   const lftp_api_err_t why[] = { LFTP_API_ERR_NOT_FOUND, LFTP_API_ERR_NOT_FOUND, LFTP_API_ERR_INVALID_ARGUMENT };
   for(int i = 0; i < 3; i++) {
      job = &dummy_job;
      assert(lftp_api_job_get(ctx, unknown[i], &job) == why[i]);
      assert(job == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
      errors = &dummy_error;
      count = 7;
      assert(lftp_api_job_errors(ctx, unknown[i], &errors, &count) == why[i]);
      assert(errors == 0 && count == 0);
      assert(lftp_api_job_release(ctx, unknown[i]) == why[i]);
   }
   job = &dummy_job;
   count = 7;
   assert(lftp_api_job_list(ctx, -1, 0, &job, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0 && count == 0);
   job = &dummy_job;
   count = 7;
   assert(lftp_api_job_list(ctx, 0, -1, &job, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0 && count == 0);
   job = &dummy_job;
   count = 7;
   assert(lftp_api_job_list(ctx, 0, 0, &job, &count) == LFTP_API_OK);
   assert(job == 0 && count == 0);   // an empty list is NULL and 0
   assert(!is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);

   lftp_api_job_free(0);
   lftp_api_job_array_free(0, 0);
   lftp_api_job_array_free(0, 5);
}

// Kill, suspend and resume seal, also when they are then refused.
static void test_m4_job_controls_seal()
{
   lftp_api_err_t (*const controls[])(lftp_api_ctx_t *, const char *) = {
      lftp_api_job_kill, lftp_api_job_suspend, lftp_api_job_resume
   };
   for(size_t i = 0; i < sizeof(controls) / sizeof(controls[0]); i++) {
      lftp_api_ctx_t *ctx = lftp_api_ctx_create();
      assert(!is_sealed(ctx));
      assert(controls[i](ctx, "job-999") == LFTP_API_ERR_NOT_FOUND);
      assert(strlen(lftp_api_last_error_message(ctx)) > 0);
      assert(is_sealed(ctx));
      lftp_api_ctx_destroy(ctx);

      ctx = lftp_api_ctx_create();
      assert(controls[i](ctx, "") == LFTP_API_ERR_INVALID_ARGUMENT);   // empty is not NULL
      assert(is_sealed(ctx));
      lftp_api_ctx_destroy(ctx);
   }
}

// A start that reaches the service seals, whether it is accepted or refused.
static void test_m4_job_start_refusals()
{
   static lftp_api_job_t dummy;
   // 0 (a zeroed struct), the next number, a large and a negative one
   const int kinds[] = { 0, LFTP_API_ACTION_SLEEP + 1, 1000, -1 };
   for(size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
      lftp_api_ctx_t *ctx = lftp_api_ctx_create();
      lftp_api_action_t a;
      memset(&a, 0, sizeof(a));
      static_assert(sizeof(a.kind) == sizeof(kinds[i]), "the enum is an int");
      memcpy(&a.kind, &kinds[i], sizeof(a.kind));   // C++ may not hold it as an enum value
      lftp_api_job_t *job = &dummy;
      assert(lftp_api_job_start(ctx, &a, &job) == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(job == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
      assert(is_sealed(ctx));
      lftp_api_ctx_destroy(ctx);
   }

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   lftp_api_job_t *job = &dummy;
   lftp_api_action_t a = mkdir_action("s999", one_dir, 1);
   assert(lftp_api_job_start(ctx, &a, &job) == LFTP_API_ERR_NOT_FOUND);
   assert(job == 0 && is_sealed(ctx));
   a = sleep_action(-1);
   job = &dummy;
   assert(lftp_api_job_start(ctx, &a, &job) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0);
   size_t count = 7;
   assert(lftp_api_job_list(ctx, 0, 0, &job, &count) == LFTP_API_OK);
   assert(job == 0 && count == 0);   // a refusal makes no job
   lftp_api_ctx_destroy(ctx);

   ctx = lftp_api_ctx_create();
   job = start_job(ctx, sleep_action(0));
   assert(is_sealed(ctx) && job->state == LFTP_API_JOB_DONE);
   lftp_api_job_free(job);
   lftp_api_ctx_destroy(ctx);
}

// A whole life in C: start, step until done, errors, release; records and paging.
static void test_m4_sleep_job_life()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   lftp_api_job_t *started = start_job(ctx, sleep_action(30));
   assert(started->state == LFTP_API_JOB_RUNNING);
   assert(!strncmp(started->job_id, "job-", 4));
   assert(!strcmp(started->type, "sleep") && !strcmp(started->label, "sleep 30ms"));
   assert(!strcmp(started->parent_id, "") && !strcmp(started->session_id, ""));
   assert(!strcmp(started->queue_id, "") && !strcmp(started->schedule_id, "") && !strcmp(started->op_id, ""));
   assert(started->kind == LFTP_API_ACTION_SLEEP && started->core == 0);
   assert(started->error_code == LFTP_API_OK && !strcmp(started->error_message, ""));
   assert(started->created_ms > 0 && started->start_ms >= started->created_ms && started->end_ms == -1);
   assert(started->items_ok == -1 && started->items_failed == -1);
   assert(started->bytes_done == -1 && started->bytes_total == -1);
   assert(started->rate_bps == -1 && started->eta_sec == -1);
   char id[64];
   copy_text(id, sizeof(id), started->job_id);
   assert(lftp_api_job_release(ctx, id) == LFTP_API_ERR_CONFLICT);

   lftp_api_job_t *done = wait_job(ctx, id);
   assert(done->state == LFTP_API_JOB_DONE && done->error_code == LFTP_API_OK);
   assert(done->end_ms >= done->start_ms && done->start_ms == started->start_ms);
   static lftp_api_fs_item_error_t dummy_error;
   lftp_api_fs_item_error_t *errors = &dummy_error;
   size_t count = 7;
   assert(lftp_api_job_errors(ctx, id, &errors, &count) == LFTP_API_OK);
   assert(errors == 0 && count == 0);
   assert(lftp_api_job_kill(ctx, id) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_job_suspend(ctx, id) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_job_resume(ctx, id) == LFTP_API_ERR_CONFLICT);

   char second[64], third[64];
   start_job_id(ctx, sleep_action(3600000), LFTP_API_JOB_RUNNING, second, sizeof(second));
   start_job_id(ctx, sleep_action(0), LFTP_API_JOB_DONE, third, sizeof(third));
   assert(strcmp(id, second) != 0 && strcmp(second, third) != 0);
   lftp_api_job_t *jobs = 0;
   assert(lftp_api_job_list(ctx, 0, 0, &jobs, &count) == LFTP_API_OK);
   assert(count == 3 && !strcmp(jobs[0].job_id, id) && !strcmp(jobs[1].job_id, second)
          && !strcmp(jobs[2].job_id, third));
   for(size_t i = 0; i < count; i++)
      check_job_text(&jobs[i]);
   lftp_api_job_t *page = 0;
   size_t page_count = 0;
   assert(lftp_api_job_list(ctx, 1, 1, &page, &page_count) == LFTP_API_OK);
   assert(page_count == 1 && !strcmp(page[0].job_id, second));
   lftp_api_job_array_free(page, page_count);
   page_count = 7;
   assert(lftp_api_job_list(ctx, 3, 0, &page, &page_count) == LFTP_API_OK);
   assert(page == 0 && page_count == 0);

   // release drops the record of the context, not what was read from it
   assert(lftp_api_job_release(ctx, id) == LFTP_API_OK);
   assert(lftp_api_job_get(ctx, id, &page) == LFTP_API_ERR_NOT_FOUND && page == 0);
   assert(lftp_api_job_release(ctx, id) == LFTP_API_ERR_NOT_FOUND);
   assert(!strcmp(done->job_id, id) && !strcmp(done->label, "sleep 30ms"));
   lftp_api_ctx_destroy(ctx);
   assert(!strcmp(started->type, "sleep") && !strcmp(jobs[1].label, "sleep 3600s"));
   lftp_api_job_free(started);
   lftp_api_job_free(done);
   lftp_api_job_array_free(jobs, count);
}

static void test_m4_job_kill_suspend_resume()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   char id[64];
   start_job_id(ctx, sleep_action(3600000), LFTP_API_JOB_RUNNING, id, sizeof(id));
   assert(lftp_api_job_resume(ctx, id) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_job_suspend(ctx, id) == LFTP_API_OK);
   assert(!strcmp(lftp_api_last_error_message(ctx), ""));
   assert(job_state(ctx, id) == LFTP_API_JOB_SUSPENDED);
   assert(lftp_api_job_suspend(ctx, id) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_job_release(ctx, id) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_job_resume(ctx, id) == LFTP_API_OK);
   assert(job_state(ctx, id) == LFTP_API_JOB_RUNNING);
   assert(lftp_api_job_suspend(ctx, id) == LFTP_API_OK);
   assert(lftp_api_job_kill(ctx, id) == LFTP_API_OK);   // a suspended one too
   lftp_api_job_t *job = get_job(ctx, id);
   assert(job->state == LFTP_API_JOB_CANCELLED && job->error_code == LFTP_API_OK && job->end_ms >= 0);
   lftp_api_job_free(job);
   assert(lftp_api_job_kill(ctx, id) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_job_release(ctx, id) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
}

// The operation of a job is the job's; 16 of them run at once.
static void test_m4_fs_job_owns_its_operation()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   assert(lftp_api_settings_set(ctx, "net:max-retries", 0, "1") == LFTP_API_OK);
   char sid[64];
   // nothing listens on port 1; the password is in an operand, so it may show in no label
   open_url(ctx, "ftp://u:S3ntinel@127.0.0.1:1/", sid, sizeof(sid));
   static const char *const secret_dir[] = { "x-S3ntinel" };
   lftp_api_job_t *job = start_job(ctx, mkdir_action(sid, secret_dir, 1));
   assert(job->state == LFTP_API_JOB_RUNNING && job->kind == LFTP_API_ACTION_FS_MKDIR);
   assert(!strcmp(job->type, "fs.mkdir") && !strcmp(job->session_id, sid));
   assert(contains(job->label, "mkdir") && contains(job->label, "***") && !contains(job->label, "S3ntinel"));
   assert(job->items_ok == 0 && job->items_failed == 0 && job->op_id[0] != '\0');
   char id[64], op_id[64];
   copy_text(id, sizeof(id), job->job_id);
   copy_text(op_id, sizeof(op_id), job->op_id);
   lftp_api_job_free(job);

   assert(lftp_api_fs_op_cancel(ctx, op_id) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_fs_op_release(ctx, op_id) == LFTP_API_ERR_CONFLICT);
   assert(fs_state(ctx, op_id) == LFTP_API_FS_RUNNING);
   assert(job_state(ctx, id) == LFTP_API_JOB_RUNNING);

   // a suspended job holds no place among the 16; resume needs one, and a new job waits for one
   assert(lftp_api_job_suspend(ctx, id) == LFTP_API_OK);
   char list_id[16][64];
   for(int i = 0; i < 16; i++)
      start_list(ctx, sid, 0, list_id[i], sizeof(list_id[i]));
   assert(lftp_api_job_resume(ctx, id) == LFTP_API_ERR_RATE_LIMITED);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   assert(job_state(ctx, id) == LFTP_API_JOB_SUSPENDED);
   char waiting[64];
   start_job_id(ctx, mkdir_action(sid, one_dir, 1), LFTP_API_JOB_WAITING, waiting, sizeof(waiting));
   job = get_job(ctx, waiting);
   assert(job->start_ms == -1 && job->end_ms == -1 && !strcmp(job->op_id, ""));
   assert(job->items_ok == -1 && job->items_failed == -1);
   lftp_api_job_free(job);
   assert(lftp_api_job_suspend(ctx, waiting) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_job_resume(ctx, waiting) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_job_kill(ctx, waiting) == LFTP_API_OK);
   assert(job_state(ctx, waiting) == LFTP_API_JOB_CANCELLED);
   assert(lftp_api_fs_op_cancel(ctx, list_id[0]) == LFTP_API_OK);
   assert(lftp_api_job_resume(ctx, id) == LFTP_API_OK);

   // kill takes effect at once, and drops the operation
   assert(lftp_api_job_kill(ctx, id) == LFTP_API_OK);
   assert(job_state(ctx, id) == LFTP_API_JOB_CANCELLED);
   lftp_api_fs_op_t *op = 0;
   assert(lftp_api_fs_op_get(ctx, op_id, &op) == LFTP_API_ERR_NOT_FOUND && op == 0);
   assert(lftp_api_settings_unset(ctx, "net:max-retries", 0) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
}

// Every item error and the job's error, without the password.
static void check_masked_errors(const lftp_api_fs_item_error_t *errors, size_t count)
{
   for(size_t i = 0; i < count; i++) {
      assert(contains(errors[i].path, "***") && !contains(errors[i].path, "S3ntinel"));
      assert(errors[i].message[0] != '\0' && !contains(errors[i].message, "S3ntinel"));
   }
}

// A job of a session with a password fails; the password is part of its operands.
static void test_m4_fs_job_errors_hold_no_password()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   assert(lftp_api_settings_set(ctx, "net:max-retries", 0, "1") == LFTP_API_OK);
   assert(lftp_api_settings_set(ctx, "net:reconnect-interval-base", 0, "0") == LFTP_API_OK);
   char sid[64], id[64], op_id[64];
   open_url(ctx, "ftp://u:S3ntinel@127.0.0.1:1/", sid, sizeof(sid));   // nothing listens there
   static const char *const secret_dirs[] = { "x-S3ntinel", "y-S3ntinel", "z-S3ntinel" };
   lftp_api_job_t *job = start_job(ctx, mkdir_action(sid, secret_dirs, 3));
   copy_text(id, sizeof(id), job->job_id);
   copy_text(op_id, sizeof(op_id), job->op_id);
   lftp_api_job_free(job);

   // the operation's own errors can be read while the job runs
   lftp_api_fs_item_error_t *errors = 0;
   size_t count = 0;
   bool seen = false;
   for(int i = 0; i < 20000 && job_state(ctx, id) == LFTP_API_JOB_RUNNING; i++) {
      assert(lftp_api_fs_op_errors(ctx, op_id, &errors, &count) == LFTP_API_OK);
      check_masked_errors(errors, count);
      seen = seen || count > 0;
      lftp_api_fs_item_error_array_free(errors, count);
      (void)lftp_api_ctx_step(ctx);
      usleep(500);
   }
   assert(seen);

   job = get_job(ctx, id);
   assert(job->state == LFTP_API_JOB_FAILED && job->items_failed == 3);
   assert(job->error_message[0] != '\0' && !contains(job->error_message, "S3ntinel"));
   assert(!contains(job->label, "S3ntinel"));
   lftp_api_job_free(job);
   for(int closed = 0; closed < 2; closed++) {
      assert(lftp_api_job_errors(ctx, id, &errors, &count) == LFTP_API_OK);
      assert(count == 3);
      check_masked_errors(errors, count);
      lftp_api_fs_item_error_array_free(errors, count);
      if(!closed)
         assert(lftp_api_session_close(ctx, sid, 1) == LFTP_API_OK);
   }
   assert(lftp_api_settings_unset(ctx, "net:reconnect-interval-base", 0) == LFTP_API_OK);
   assert(lftp_api_settings_unset(ctx, "net:max-retries", 0) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
}

// Changes on a file: session: one that works and one with item errors. The errors
// outlive the job and the context.
static void test_m4_fs_job_results()
{
   char root[256], made[300];
   make_sandbox(root, sizeof(root));
   join_path(made, sizeof(made), root, "d");
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   char sid[64], id[64];
   open_file_session(ctx, root, sid, sizeof(sid));

   lftp_api_job_t *job = start_job(ctx, mkdir_action(sid, one_dir, 1));
   copy_text(id, sizeof(id), job->job_id);
   lftp_api_job_free(job);
   job = wait_job(ctx, id);
   assert(job->state == LFTP_API_JOB_DONE && job->items_ok == 1 && job->items_failed == 0);
   lftp_api_job_free(job);
   struct stat sb;
   assert(stat(made, &sb) == 0 && S_ISDIR(sb.st_mode));

   job = start_job(ctx, mkdir_action(sid, one_dir, 1));   // it exists now
   copy_text(id, sizeof(id), job->job_id);
   lftp_api_job_free(job);
   job = wait_job(ctx, id);
   assert(job->state == LFTP_API_JOB_FAILED && job->error_code != LFTP_API_OK);
   assert(job->error_message[0] != '\0' && job->items_ok == 0 && job->items_failed == 1);
   lftp_api_fs_item_error_t *errors = 0;
   size_t count = 0;
   assert(lftp_api_job_errors(ctx, id, &errors, &count) == LFTP_API_OK);
   assert(count == 1 && errors[0].code == job->error_code);
   assert(!strcmp(errors[0].path, "d") && errors[0].message[0] != '\0');
   assert(lftp_api_job_release(ctx, id) == LFTP_API_OK);
   assert(lftp_api_session_close(ctx, sid, 1) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
   assert(!strcmp(errors[0].path, "d") && errors[0].message[0] != '\0' && job->error_message[0] != '\0');
   lftp_api_fs_item_error_array_free(errors, count);
   lftp_api_job_free(job);
   assert(rmdir(made) == 0 && rmdir(root) == 0);
}

// Login, anonymous login and close cancel the session's jobs, and no others.
static void test_m4_session_calls_cancel_jobs()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   char a[64], b[64], sleeper[64], job_a[64], job_b[64];
   open_url(ctx, ftp_url, a, sizeof(a));
   open_url(ctx, ftp_url, b, sizeof(b));
   start_job_id(ctx, sleep_action(3600000), LFTP_API_JOB_RUNNING, sleeper, sizeof(sleeper));
   start_job_id(ctx, mkdir_action(b, one_dir, 1), LFTP_API_JOB_RUNNING, job_b, sizeof(job_b));

   start_job_id(ctx, mkdir_action(a, one_dir, 1), LFTP_API_JOB_RUNNING, job_a, sizeof(job_a));
   lftp_api_session_info_t *info = 0;
   assert(lftp_api_session_login(ctx, a, "v", "pw2", 0, &info) == LFTP_API_OK);
   lftp_api_session_info_free(info);
   assert(job_state(ctx, job_a) == LFTP_API_JOB_CANCELLED);

   start_job_id(ctx, mkdir_action(a, one_dir, 1), LFTP_API_JOB_RUNNING, job_a, sizeof(job_a));
   assert(lftp_api_session_anon(ctx, a, 0, &info) == LFTP_API_OK);
   lftp_api_session_info_free(info);
   assert(job_state(ctx, job_a) == LFTP_API_JOB_CANCELLED);

   start_job_id(ctx, mkdir_action(a, one_dir, 1), LFTP_API_JOB_RUNNING, job_a, sizeof(job_a));
   assert(lftp_api_session_close(ctx, a, 1) == LFTP_API_OK);
   assert(job_state(ctx, job_a) == LFTP_API_JOB_CANCELLED);
   assert(job_state(ctx, job_b) == LFTP_API_JOB_RUNNING);
   assert(job_state(ctx, sleeper) == LFTP_API_JOB_RUNNING);
   lftp_api_ctx_destroy(ctx);
}

// Destroying a context with running, suspended, waiting and ended jobs.
static void test_m4_destroy_with_jobs()
{
   lftp_api_ctx_t *observer = lftp_api_ctx_create();
   assert(observer != 0);
   (void)lftp_api_ctx_step(observer);
   const int before = task_count(observer);
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   char sid[64], id[64], held[64], list_id[64];
   open_url(ctx, ftp_url, sid, sizeof(sid));
   start_job_id(ctx, sleep_action(0), LFTP_API_JOB_DONE, id, sizeof(id));
   start_job_id(ctx, mkdir_action(sid, one_dir, 1), LFTP_API_JOB_RUNNING, held, sizeof(held));
   assert(lftp_api_job_suspend(ctx, held) == LFTP_API_OK);
   for(int i = 0; i < 16; i++)
      start_list(ctx, sid, 0, list_id, sizeof(list_id));
   start_job_id(ctx, mkdir_action(sid, one_dir, 1), LFTP_API_JOB_WAITING, id, sizeof(id));
   (void)lftp_api_ctx_step(ctx);   // the connections are under way
   assert(task_count(observer) > before);
   lftp_api_ctx_destroy(ctx);
   assert(task_count(observer) == before);
   (void)lftp_api_ctx_step(observer);
   lftp_api_ctx_destroy(observer);
}

// ---------------------------------------------------------------------------
// Milestone 4: queues
// ---------------------------------------------------------------------------

// Text fields are never NULL.
static void check_queue_text(const lftp_api_queue_t *q)
{
   assert(q->queue_id != 0 && q->name != 0);
}

// Creates a queue; its id is copied to `id`.
static void create_queue(lftp_api_ctx_t *ctx, const char *name, int parallel, int frozen,
                         char *id, size_t size)
{
   lftp_api_queue_t *q = 0;
   assert(lftp_api_queue_create(ctx, name, parallel, frozen, &q) == LFTP_API_OK);
   assert(q != 0);
   check_queue_text(q);
   copy_text(id, size, q->queue_id);
   lftp_api_queue_free(q);
}

// Adds an item, which waits; its id is copied to `id`.
static void add_item(lftp_api_ctx_t *ctx, const char *queue_id, const lftp_api_action_t &a, long position,
                     char *id, size_t size)
{
   lftp_api_job_t *job = 0;
   assert(lftp_api_queue_add(ctx, queue_id, &a, position, &job) == LFTP_API_OK);
   assert(job != 0);
   check_job_text(job);
   assert(job->state == LFTP_API_JOB_WAITING);
   assert(!strcmp(job->queue_id, queue_id) && !strcmp(job->schedule_id, ""));
   copy_text(id, size, job->job_id);
   lftp_api_job_free(job);
}

// The one queue with this id, read through the list.
static void read_queue(lftp_api_ctx_t *ctx, const char *queue_id, int *frozen, int *parallel,
                       long long *waiting, long long *active)
{
   lftp_api_queue_t *queues = 0;
   size_t count = 0;
   assert(lftp_api_queue_list(ctx, &queues, &count) == LFTP_API_OK);
   size_t i = 0;
   while(i < count && strcmp(queues[i].queue_id, queue_id) != 0)
      i++;
   assert(i < count);
   *frozen = queues[i].frozen;
   *parallel = queues[i].parallel;
   *waiting = queues[i].waiting;
   *active = queues[i].active;
   lftp_api_queue_array_free(queues, count);
}

// The waiting items of a queue are exactly these, in this order.
static void check_items(lftp_api_ctx_t *ctx, const char *queue_id, const char *const *ids, size_t n)
{
   lftp_api_job_t *items = 0;
   size_t count = 7;
   assert(lftp_api_queue_items(ctx, queue_id, 0, 0, &items, &count) == LFTP_API_OK);
   assert(count == n && (n > 0) == (items != 0));
   for(size_t i = 0; i < n; i++) {
      check_job_text(&items[i]);
      assert(!strcmp(items[i].job_id, ids[i]));
      assert(!strcmp(items[i].queue_id, queue_id) && !strcmp(items[i].schedule_id, ""));
      assert(items[i].state == LFTP_API_JOB_WAITING);
   }
   lftp_api_job_array_free(items, count);
}

static void test_m4_queue_null_guards_and_free_helpers()
{
   const lftp_api_action_t a = sleep_action(0);
   static lftp_api_queue_t dummy_queue;
   static lftp_api_job_t dummy_job;
   lftp_api_queue_t *q = &dummy_queue;
   lftp_api_job_t *job = &dummy_job;
   size_t count = 7;

   // NULL ctx: refused, and every output is still zeroed
   assert(lftp_api_queue_create(0, "n", 1, 0, &q) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(q == 0);
   q = &dummy_queue;
   assert(lftp_api_queue_list(0, &q, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(q == 0 && count == 0);
   count = 7;
   assert(lftp_api_queue_items(0, "queue-1", 0, 0, &job, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0 && count == 0);
   job = &dummy_job;
   assert(lftp_api_queue_add(0, "queue-1", &a, -1, &job) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0);
   assert(lftp_api_queue_delete(0, "queue-1") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_queue_move(0, "job-1", 0, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_queue_remove(0, "job-1") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_queue_freeze(0, "queue-1") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_queue_start(0, "queue-1") == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_queue_set_parallel(0, "queue-1", 2) == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);

   // NULL arguments and outputs: refused before the policy is sealed
#define REFUSED_NULL(call) do { assert((call) == LFTP_API_ERR_INVALID_ARGUMENT); \
      assert(strlen(lftp_api_last_error_message(ctx)) > 0); assert(!is_sealed(ctx)); } while(0)
   REFUSED_NULL(lftp_api_queue_create(ctx, "n", 1, 0, 0));
   REFUSED_NULL(lftp_api_queue_delete(ctx, 0));
   job = &dummy_job;
   REFUSED_NULL(lftp_api_queue_add(ctx, 0, &a, -1, &job));
   assert(job == 0);
   job = &dummy_job;
   REFUSED_NULL(lftp_api_queue_add(ctx, "queue-1", 0, -1, &job));
   assert(job == 0);
   REFUSED_NULL(lftp_api_queue_add(ctx, "queue-1", &a, -1, 0));
   REFUSED_NULL(lftp_api_queue_move(ctx, 0, "queue-1", 0));
   REFUSED_NULL(lftp_api_queue_remove(ctx, 0));
   REFUSED_NULL(lftp_api_queue_freeze(ctx, 0));
   REFUSED_NULL(lftp_api_queue_start(ctx, 0));
   REFUSED_NULL(lftp_api_queue_set_parallel(ctx, 0, 2));

   // the reads never seal; refused ones zero their outputs
   count = 7;
   REFUSED_NULL(lftp_api_queue_list(ctx, 0, &count));
   assert(count == 0);
   q = &dummy_queue;
   REFUSED_NULL(lftp_api_queue_list(ctx, &q, 0));
   assert(q == 0);
   count = 7;
   REFUSED_NULL(lftp_api_queue_items(ctx, "queue-1", 0, 0, 0, &count));
   assert(count == 0);
   job = &dummy_job;
   REFUSED_NULL(lftp_api_queue_items(ctx, "queue-1", 0, 0, &job, 0));
   assert(job == 0);
   job = &dummy_job;
   count = 7;
   REFUSED_NULL(lftp_api_queue_items(ctx, 0, 0, 0, &job, &count));
   assert(job == 0 && count == 0);
   job = &dummy_job;
   count = 7;
   assert(lftp_api_queue_items(ctx, "queue-999", 0, 0, &job, &count) == LFTP_API_ERR_NOT_FOUND);
   assert(job == 0 && count == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
#undef REFUSED_NULL
   q = &dummy_queue;
   count = 7;
   assert(lftp_api_queue_list(ctx, &q, &count) == LFTP_API_OK);
   assert(q == 0 && count == 0);   // an empty list is NULL and 0
   assert(!strcmp(lftp_api_last_error_message(ctx), ""));
   assert(!is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);

   lftp_api_queue_free(0);
   lftp_api_queue_array_free(0, 0);
   lftp_api_queue_array_free(0, 5);
}

static lftp_api_err_t call_create(lftp_api_ctx_t *ctx)
{
   lftp_api_queue_t *q = 0;
   const lftp_api_err_t err = lftp_api_queue_create(ctx, 0, 17, 0, &q);   // refused
   assert(q == 0);
   return err;
}

static lftp_api_err_t call_delete(lftp_api_ctx_t *ctx)
{
   return lftp_api_queue_delete(ctx, "queue-999");
}

static lftp_api_err_t call_add(lftp_api_ctx_t *ctx)
{
   const lftp_api_action_t a = sleep_action(0);
   static lftp_api_job_t dummy;
   lftp_api_job_t *job = &dummy;
   const lftp_api_err_t err = lftp_api_queue_add(ctx, "queue-999", &a, -1, &job);
   assert(job == 0);
   return err;
}

static lftp_api_err_t call_move(lftp_api_ctx_t *ctx)
{
   return lftp_api_queue_move(ctx, "job-999", 0, 0);
}

static lftp_api_err_t call_remove(lftp_api_ctx_t *ctx)
{
   return lftp_api_queue_remove(ctx, "job-999");
}

static lftp_api_err_t call_freeze(lftp_api_ctx_t *ctx)
{
   return lftp_api_queue_freeze(ctx, "queue-999");
}

static lftp_api_err_t call_start(lftp_api_ctx_t *ctx)
{
   return lftp_api_queue_start(ctx, "queue-999");
}

static lftp_api_err_t call_set_parallel(lftp_api_ctx_t *ctx)
{
   return lftp_api_queue_set_parallel(ctx, "queue-999", 2);
}

// Every queue call but the two reads seals, also when it is then refused.
static void test_m4_queue_calls_seal()
{
   lftp_api_err_t (*const calls[])(lftp_api_ctx_t *) = {
      call_create, call_delete, call_add, call_move, call_remove, call_freeze, call_start, call_set_parallel
   };
   for(size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
      lftp_api_ctx_t *ctx = lftp_api_ctx_create();
      assert(!is_sealed(ctx));
      const lftp_api_err_t err = calls[i](ctx);
      assert(err == (i == 0 ? LFTP_API_ERR_INVALID_ARGUMENT : LFTP_API_ERR_NOT_FOUND));
      assert(strlen(lftp_api_last_error_message(ctx)) > 0);
      assert(is_sealed(ctx));
      lftp_api_ctx_destroy(ctx);
   }

   // and when it is accepted
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   char id[64];
   create_queue(ctx, 0, 0, 0, id, sizeof(id));
   assert(is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);
}

// What the service refuses: the outputs are zeroed and nothing is made.
static void test_m4_queue_refusals()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   static lftp_api_queue_t dummy_queue;
   static lftp_api_job_t dummy_job;
   lftp_api_queue_t *q = &dummy_queue;
   char long_name[258];
   memset(long_name, 'a', sizeof(long_name));
   long_name[257] = '\0';
   const char *const names[] = { long_name, "a\nb", "n", "n" };
   const int parallel[] = { 1, 1, -1, 17 };
   for(int i = 0; i < 4; i++) {
      q = &dummy_queue;
      assert(lftp_api_queue_create(ctx, names[i], parallel[i], 0, &q) == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(q == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   }
   size_t count = 7;
   assert(lftp_api_queue_list(ctx, &q, &count) == LFTP_API_OK);
   assert(q == 0 && count == 0);   // a refusal makes no queue

   char id[64];
   create_queue(ctx, 0, 0, 1, id, sizeof(id));
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));   // a zeroed struct is no action
   lftp_api_job_t *job = &dummy_job;
   assert(lftp_api_queue_add(ctx, id, &a, -1, &job) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0);
   a = sleep_action(0);
   job = &dummy_job;
   assert(lftp_api_queue_add(ctx, id, &a, -2, &job) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0);
   job = &dummy_job;
   assert(lftp_api_queue_add(ctx, "", &a, -1, &job) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0);
   a = mkdir_action("s999", one_dir, 1);
   job = &dummy_job;
   assert(lftp_api_queue_add(ctx, id, &a, -1, &job) == LFTP_API_ERR_NOT_FOUND);
   assert(job == 0);
   check_items(ctx, id, 0, 0);
   assert(lftp_api_job_list(ctx, 0, 0, &job, &count) == LFTP_API_OK);
   assert(job == 0 && count == 0);

   job = &dummy_job;
   count = 7;
   assert(lftp_api_queue_items(ctx, id, -1, 0, &job, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0 && count == 0);
   job = &dummy_job;
   count = 7;
   assert(lftp_api_queue_items(ctx, id, 0, -1, &job, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(job == 0 && count == 0);
   assert(lftp_api_queue_set_parallel(ctx, id, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_queue_set_parallel(ctx, id, 17) == LFTP_API_ERR_INVALID_ARGUMENT);

   // only a job that waits in a queue can be moved or removed
   char direct[64], item[64];
   start_job_id(ctx, sleep_action(3600000), LFTP_API_JOB_RUNNING, direct, sizeof(direct));
   assert(lftp_api_queue_move(ctx, direct, id, 0) == LFTP_API_ERR_CONFLICT);
   assert(lftp_api_queue_remove(ctx, direct) == LFTP_API_ERR_CONFLICT);
   add_item(ctx, id, sleep_action(0), -1, item, sizeof(item));
   assert(lftp_api_queue_move(ctx, item, "queue-999", 0) == LFTP_API_ERR_NOT_FOUND);
   assert(lftp_api_queue_move(ctx, item, 0, -2) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_queue_remove(ctx, "core-999") == LFTP_API_ERR_NOT_FOUND);
   lftp_api_ctx_destroy(ctx);
}

// A whole life in C: fill a frozen queue, edit it, let it run, delete it.
static void test_m4_queue_life()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   lftp_api_queue_t *made = 0;
   assert(lftp_api_queue_create(ctx, "night", 0, 1, &made) == LFTP_API_OK);
   assert(made != 0 && !strncmp(made->queue_id, "queue-", 6) && !strcmp(made->name, "night"));
   assert(made->frozen == 1 && made->parallel == 1 && made->waiting == 0 && made->active == 0);
   char id[64], other[64];
   copy_text(id, sizeof(id), made->queue_id);
   create_queue(ctx, 0, 2, 0, other, sizeof(other));
   assert(strcmp(id, other) != 0);

   // ids in the order a, b, c; the queue holds c, a, b
   char a[64], b[64], c[64];
   add_item(ctx, id, sleep_action(3600000), -1, a, sizeof(a));
   add_item(ctx, id, sleep_action(0), 99, b, sizeof(b));
   add_item(ctx, id, sleep_action(0), 0, c, sizeof(c));
   const char *const added[] = { c, a, b };
   check_items(ctx, id, added, 3);
   lftp_api_job_t *page = 0;
   size_t page_count = 0;
   assert(lftp_api_queue_items(ctx, id, 1, 1, &page, &page_count) == LFTP_API_OK);
   assert(page_count == 1 && !strcmp(page[0].job_id, a));
   lftp_api_job_array_free(page, page_count);
   assert(lftp_api_queue_items(ctx, id, 3, 0, &page, &page_count) == LFTP_API_OK);
   assert(page == 0 && page_count == 0);

   assert(lftp_api_queue_move(ctx, c, 0, -1) == LFTP_API_OK);
   assert(!strcmp(lftp_api_last_error_message(ctx), ""));
   const char *const moved[] = { a, b, c };
   check_items(ctx, id, moved, 3);
   assert(lftp_api_queue_move(ctx, c, "", 0) == LFTP_API_OK);   // "" is the same queue too
   check_items(ctx, id, added, 3);
   assert(lftp_api_queue_remove(ctx, c) == LFTP_API_OK);
   assert(job_state(ctx, c) == LFTP_API_JOB_CANCELLED);   // the record stays
   assert(lftp_api_queue_remove(ctx, c) == LFTP_API_ERR_CONFLICT);
   const char *const left[] = { a, b };
   check_items(ctx, id, left, 2);

   // a frozen queue starts nothing
   int frozen = 0, parallel = 0;
   long long waiting = 0, active = 0;
   (void)lftp_api_ctx_step(ctx);
   read_queue(ctx, id, &frozen, &parallel, &waiting, &active);
   assert(frozen == 1 && parallel == 1 && waiting == 2 && active == 0);
   // started, one at a time: the long sleep first
   assert(lftp_api_queue_start(ctx, id) == LFTP_API_OK);
   assert(job_state(ctx, a) == LFTP_API_JOB_WAITING);   // only a step starts items
   (void)lftp_api_ctx_step(ctx);
   assert(job_state(ctx, a) == LFTP_API_JOB_RUNNING && job_state(ctx, b) == LFTP_API_JOB_WAITING);
   assert(lftp_api_queue_move(ctx, a, other, 0) == LFTP_API_ERR_CONFLICT);
   read_queue(ctx, id, &frozen, &parallel, &waiting, &active);
   assert(frozen == 0 && waiting == 1 && active == 1);
   // a second place lets the other one run beside it
   assert(lftp_api_queue_set_parallel(ctx, id, 2) == LFTP_API_OK);
   lftp_api_job_t *done = wait_job(ctx, b);
   assert(done->state == LFTP_API_JOB_DONE);
   assert(!strcmp(done->queue_id, id) && !strcmp(done->schedule_id, ""));
   assert(job_state(ctx, a) == LFTP_API_JOB_RUNNING);

   // freezing lets the running one go on; a moved item runs in its new queue
   assert(lftp_api_queue_freeze(ctx, id) == LFTP_API_OK);
   char d[64], e[64];
   add_item(ctx, id, sleep_action(0), -1, d, sizeof(d));
   add_item(ctx, id, sleep_action(3600000), -1, e, sizeof(e));
   assert(lftp_api_queue_move(ctx, d, other, -1) == LFTP_API_OK);
   lftp_api_job_t *job = wait_job(ctx, d);
   assert(job->state == LFTP_API_JOB_DONE && !strcmp(job->queue_id, other));
   lftp_api_job_free(job);
   assert(job_state(ctx, a) == LFTP_API_JOB_RUNNING && job_state(ctx, e) == LFTP_API_JOB_WAITING);

   // deleting cancels what waits; the running job goes on and keeps the id
   assert(lftp_api_queue_delete(ctx, id) == LFTP_API_OK);
   assert(job_state(ctx, e) == LFTP_API_JOB_CANCELLED);
   job = get_job(ctx, a);
   assert(job->state == LFTP_API_JOB_RUNNING);
   assert(!strcmp(job->queue_id, id) && !strcmp(job->schedule_id, ""));
   lftp_api_job_free(job);
   assert(lftp_api_queue_delete(ctx, id) == LFTP_API_ERR_NOT_FOUND);
   assert(lftp_api_queue_items(ctx, id, 0, 0, &page, &page_count) == LFTP_API_ERR_NOT_FOUND);
   lftp_api_queue_t *queues = 0;
   size_t count = 0;
   assert(lftp_api_queue_list(ctx, &queues, &count) == LFTP_API_OK);
   assert(count == 1 && !strcmp(queues[0].queue_id, other) && !strcmp(queues[0].name, ""));
   assert(queues[0].parallel == 2 && queues[0].frozen == 0);

   // copies stay valid without the context
   lftp_api_ctx_destroy(ctx);
   assert(!strcmp(made->name, "night") && !strcmp(queues[0].name, "") && !strcmp(done->label, "sleep 0s"));
   lftp_api_queue_free(made);
   lftp_api_queue_array_free(queues, count);
   lftp_api_job_free(done);
}

// A password of a URL in a queue's name is not returned.
static void test_m4_queue_names_hold_no_password()
{
   static const struct { const char *given, *shown; } rows[] = {
      { "ftp://bob:S3ntinel@host/", "ftp://bob:***@host/" },
      { "ftp://bob:S3nti nel@host/", "ftp://bob:***@host/" },
      { "ftp://a:S3ntinel@h1/ ftp://b:S3ntinel2@h2/", "ftp://a:***@h1/ ftp://b:***@h2/" },
      { "nightly copy, a@b 50% #1", "nightly copy, a@b 50% #1" },
   };
   const size_t rows_count = sizeof(rows) / sizeof(rows[0]);
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   for(size_t i = 0; i < rows_count; i++) {
      lftp_api_queue_t *q = 0;
      assert(lftp_api_queue_create(ctx, rows[i].given, 1, 0, &q) == LFTP_API_OK);
      assert(!strcmp(q->name, rows[i].shown));
      lftp_api_queue_free(q);
   }
   lftp_api_queue_t *queues = 0;
   size_t count = 0;
   assert(lftp_api_queue_list(ctx, &queues, &count) == LFTP_API_OK && count == rows_count);
   for(size_t i = 0; i < count; i++)
      assert(!strcmp(queues[i].name, rows[i].shown));
   lftp_api_queue_array_free(queues, count);
   lftp_api_ctx_destroy(ctx);
}

// File system items: the session calls cancel what waits, and a context can be
// destroyed with queued and running items.
static void test_m4_queue_fs_items()
{
   lftp_api_ctx_t *observer = lftp_api_ctx_create();
   assert(observer != 0);
   (void)lftp_api_ctx_step(observer);
   const int before = task_count(observer);
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   char sid[64], other[64], id[64], first[64], second[64], third[64];
   open_url(ctx, ftp_url, sid, sizeof(sid));
   open_url(ctx, ftp_url, other, sizeof(other));
   create_queue(ctx, "q", 1, 0, id, sizeof(id));
   add_item(ctx, id, mkdir_action(sid, one_dir, 1), -1, first, sizeof(first));
   add_item(ctx, id, mkdir_action(sid, one_dir, 1), -1, second, sizeof(second));
   add_item(ctx, id, mkdir_action(other, one_dir, 1), -1, third, sizeof(third));
   (void)lftp_api_ctx_step(ctx);
   assert(job_state(ctx, first) == LFTP_API_JOB_RUNNING);
   assert(lftp_api_session_close(ctx, sid, 1) == LFTP_API_OK);
   assert(job_state(ctx, first) == LFTP_API_JOB_CANCELLED);
   assert(job_state(ctx, second) == LFTP_API_JOB_CANCELLED);
   assert(job_state(ctx, third) == LFTP_API_JOB_WAITING);
   (void)lftp_api_ctx_step(ctx);
   assert(job_state(ctx, third) == LFTP_API_JOB_RUNNING);
   add_item(ctx, id, mkdir_action(other, one_dir, 1), -1, second, sizeof(second));
   (void)lftp_api_ctx_step(ctx);   // the connections are under way
   assert(task_count(observer) > before);
   lftp_api_ctx_destroy(ctx);
   assert(task_count(observer) == before);
   (void)lftp_api_ctx_step(observer);
   lftp_api_ctx_destroy(observer);
}

// ---------------------------------------------------------------------------
// Milestone 4: schedules
// ---------------------------------------------------------------------------

static lftp_api_schedule_params_t at_once()
{
   lftp_api_schedule_params_t p;
   memset(&p, 0, sizeof(p));   // a zeroed struct is one run at once
   return p;
}

static lftp_api_schedule_params_t repeat_params(long long delay_ms, long max_count,
                                                lftp_api_repeat_stop_t stop)
{
   lftp_api_schedule_params_t p = at_once();
   p.repeat = 1;
   p.delay_ms = delay_ms;
   p.max_count = max_count;
   p.stop = stop;
   return p;
}

// Text fields are never NULL.
static void check_schedule_text(const lftp_api_schedule_t *s)
{
   assert(s->schedule_id != 0 && s->type != 0 && s->label != 0);
   assert(s->session_id != 0 && s->last_job_id != 0);
}

// Creates a schedule; the caller frees it.
static lftp_api_schedule_t *create_schedule(lftp_api_ctx_t *ctx, const lftp_api_action_t &a,
                                            const lftp_api_schedule_params_t &p)
{
   lftp_api_schedule_t *s = 0;
   assert(lftp_api_schedule_create(ctx, &a, &p, &s) == LFTP_API_OK);
   assert(s != 0);
   check_schedule_text(s);
   return s;
}

static void create_schedule_id(lftp_api_ctx_t *ctx, const lftp_api_action_t &a,
                               const lftp_api_schedule_params_t &p, char *id, size_t size)
{
   lftp_api_schedule_t *s = create_schedule(ctx, a, p);
   copy_text(id, size, s->schedule_id);
   lftp_api_schedule_free(s);
}

// What changes in a schedule, read through the list.
struct schedule_state {
   long runs;
   int last_state, ended;
   long long next_run_ms;
   char last_job_id[64];
};

static void read_schedule(lftp_api_ctx_t *ctx, const char *id, schedule_state *out)
{
   lftp_api_schedule_t *items = 0;
   size_t count = 0;
   assert(lftp_api_schedule_list(ctx, &items, &count) == LFTP_API_OK);
   size_t i = 0;
   while(i < count && strcmp(items[i].schedule_id, id) != 0)
      i++;
   assert(i < count);
   check_schedule_text(&items[i]);
   out->runs = items[i].runs;
   out->last_state = items[i].last_state;
   out->ended = items[i].ended;
   out->next_run_ms = items[i].next_run_ms;
   copy_text(out->last_job_id, sizeof(out->last_job_id), items[i].last_job_id);
   lftp_api_schedule_array_free(items, count);
}

// Steps until the schedule has ended.
static void wait_schedule(lftp_api_ctx_t *ctx, const char *id, schedule_state *out)
{
   for(int i = 0; i < 4000; i++) {
      read_schedule(ctx, id, out);
      if(out->ended)
         return;
      (void)lftp_api_ctx_step(ctx);
      usleep(1000);
   }
   assert(!"the schedule did not end");
}

static void check_no_schedule(lftp_api_ctx_t *ctx)
{
   static lftp_api_schedule_t dummy;
   lftp_api_schedule_t *items = &dummy;
   size_t count = 7;
   assert(lftp_api_schedule_list(ctx, &items, &count) == LFTP_API_OK);
   assert(items == 0 && count == 0);   // an empty list is NULL and 0
}

static void test_m4_schedule_null_guards_and_free_helpers()
{
   const lftp_api_action_t a = sleep_action(0);
   const lftp_api_schedule_params_t p = at_once();
   static lftp_api_schedule_t dummy;
   lftp_api_schedule_t *s = &dummy;
   size_t count = 7;

   // NULL ctx: refused, and every output is still zeroed
   assert(lftp_api_schedule_create(0, &a, &p, &s) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(s == 0);
   s = &dummy;
   assert(lftp_api_schedule_list(0, &s, &count) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(s == 0 && count == 0);
   assert(lftp_api_schedule_delete(0, "sched-1") == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   // NULL arguments and outputs: refused before the policy is sealed
#define REFUSED_NULL(call) do { assert((call) == LFTP_API_ERR_INVALID_ARGUMENT); \
      assert(strlen(lftp_api_last_error_message(ctx)) > 0); assert(!is_sealed(ctx)); } while(0)
   s = &dummy;
   REFUSED_NULL(lftp_api_schedule_create(ctx, 0, &p, &s));
   assert(s == 0);
   s = &dummy;
   REFUSED_NULL(lftp_api_schedule_create(ctx, &a, 0, &s));
   assert(s == 0);
   REFUSED_NULL(lftp_api_schedule_create(ctx, &a, &p, 0));
   REFUSED_NULL(lftp_api_schedule_delete(ctx, 0));
   count = 7;
   REFUSED_NULL(lftp_api_schedule_list(ctx, 0, &count));
   assert(count == 0);
   s = &dummy;
   REFUSED_NULL(lftp_api_schedule_list(ctx, &s, 0));
   assert(s == 0);
#undef REFUSED_NULL
   check_no_schedule(ctx);
   assert(!strcmp(lftp_api_last_error_message(ctx), "") && !is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);

   lftp_api_schedule_free(0);
   lftp_api_schedule_array_free(0, 0);
   lftp_api_schedule_array_free(0, 5);
}

// Create and delete seal, also when they are then refused.
static void test_m4_schedule_calls_seal()
{
   const char *const ids[] = { "sched-999", "" };
   const lftp_api_err_t why[] = { LFTP_API_ERR_NOT_FOUND, LFTP_API_ERR_INVALID_ARGUMENT };
   for(int i = 0; i < 2; i++) {
      lftp_api_ctx_t *ctx = lftp_api_ctx_create();
      assert(!is_sealed(ctx));
      assert(lftp_api_schedule_delete(ctx, ids[i]) == why[i]);
      assert(strlen(lftp_api_last_error_message(ctx)) > 0 && is_sealed(ctx));
      lftp_api_ctx_destroy(ctx);
   }

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   const lftp_api_schedule_params_t p = at_once();
   lftp_api_schedule_t *s = 0;
   assert(lftp_api_schedule_create(ctx, &a, &p, &s) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(s == 0 && is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);

   ctx = lftp_api_ctx_create();
   lftp_api_schedule_free(create_schedule(ctx, sleep_action(0), p));
   assert(is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);
}

// What is refused: the output is zeroed and nothing is made.
static void test_m4_schedule_refusals()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   static lftp_api_schedule_t dummy;
   const lftp_api_action_t a = sleep_action(0);

   lftp_api_schedule_params_t bad[9];
   for(int i = 0; i < 9; i++)
      bad[i] = i < 4 ? at_once() : repeat_params(1000, 0, LFTP_API_REPEAT_ALWAYS);
   bad[0].at_sec = -1;
   bad[1].delay_ms = 1000;               // the three fields of "repeat" in "at"
   bad[2].max_count = 1;
   bad[3].stop = LFTP_API_REPEAT_UNTIL_OK;
   bad[4].delay_ms = 99;
   bad[5].delay_ms = 0;
   bad[6].delay_ms = 365LL * 24 * 60 * 60 * 1000 + 1;
   bad[7].max_count = -1;
   bad[8].at_sec = -1;
   for(int i = 0; i < 9; i++) {
      lftp_api_schedule_t *s = &dummy;
      assert(lftp_api_schedule_create(ctx, &a, &bad[i], &s) == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(s == 0 && strlen(lftp_api_last_error_message(ctx)) > 0);
   }
   // a stop rule that is none, set as a C caller can
   const int stops[] = { 3, -1, 1000 };
   for(int i = 0; i < 3; i++) {
      for(int repeat = 0; repeat < 2; repeat++) {
         lftp_api_schedule_params_t p = repeat ? repeat_params(1000, 0, LFTP_API_REPEAT_ALWAYS) : at_once();
         static_assert(sizeof(p.stop) == sizeof(stops[i]), "the enum is an int");
         memcpy(&p.stop, &stops[i], sizeof(p.stop));
         lftp_api_schedule_t *s = &dummy;
         assert(lftp_api_schedule_create(ctx, &a, &p, &s) == LFTP_API_ERR_INVALID_ARGUMENT);
         assert(s == 0);
      }
   }
   // the action is refused as by lftp_api_job_start()
   const lftp_api_schedule_params_t p = at_once();
   lftp_api_action_t refused = sleep_action(-1);
   lftp_api_schedule_t *s = &dummy;
   assert(lftp_api_schedule_create(ctx, &refused, &p, &s) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(s == 0);
   refused = mkdir_action("s999", one_dir, 1);
   s = &dummy;
   assert(lftp_api_schedule_create(ctx, &refused, &p, &s) == LFTP_API_ERR_NOT_FOUND);
   assert(s == 0);
   check_no_schedule(ctx);

   // any "repeat" but 0 is "repeat"
   lftp_api_schedule_params_t many = repeat_params(1000, 0, LFTP_API_REPEAT_ALWAYS);
   many.repeat = 7;
   s = create_schedule(ctx, a, many);
   assert(s->params.repeat == 1 && s->params.delay_ms == 1000);
   lftp_api_schedule_free(s);
   lftp_api_ctx_destroy(ctx);
}

// A whole life in C: create, step, the runs, delete.
static void test_m4_schedule_life()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   lftp_api_schedule_t *once = create_schedule(ctx, sleep_action(0), at_once());
   assert(!strncmp(once->schedule_id, "sched-", 6));
   assert(!strcmp(once->type, "sleep") && !strcmp(once->label, "sleep 0s"));
   assert(!strcmp(once->session_id, "") && !strcmp(once->last_job_id, ""));
   assert(once->params.repeat == 0 && once->params.at_sec == 0 && once->params.delay_ms == 0);
   assert(once->params.max_count == 0 && once->params.stop == LFTP_API_REPEAT_ALWAYS);
   assert(once->runs == 0 && once->last_state == -1 && once->ended == 0 && once->next_run_ms == 0);
   lftp_api_job_t *jobs = 0;
   size_t count = 7;
   assert(lftp_api_job_list(ctx, 0, 0, &jobs, &count) == LFTP_API_OK);
   assert(jobs == 0 && count == 0);   // only a step makes a run

   schedule_state state;
   wait_schedule(ctx, once->schedule_id, &state);
   assert(state.runs == 1 && state.last_state == LFTP_API_JOB_DONE && state.next_run_ms == -1);
   lftp_api_job_t *run = get_job(ctx, state.last_job_id);
   assert(!strcmp(run->schedule_id, once->schedule_id) && !strcmp(run->queue_id, ""));
   assert(run->state == LFTP_API_JOB_DONE);
   lftp_api_job_free(run);

   // the stop rules: a sleep is always DONE
   char twice[64], until_ok[64], while_ok[64];
   create_schedule_id(ctx, sleep_action(0), repeat_params(100, 2, LFTP_API_REPEAT_ALWAYS),
                      twice, sizeof(twice));
   create_schedule_id(ctx, sleep_action(0), repeat_params(100, 0, LFTP_API_REPEAT_UNTIL_OK),
                      until_ok, sizeof(until_ok));
   create_schedule_id(ctx, sleep_action(0), repeat_params(3600000, 0, LFTP_API_REPEAT_WHILE_OK),
                      while_ok, sizeof(while_ok));
   (void)lftp_api_ctx_step(ctx);
   read_schedule(ctx, twice, &state);
   assert(state.runs == 1 && state.ended == 0 && state.next_run_ms > 0);
   read_schedule(ctx, until_ok, &state);
   assert(state.runs == 1 && state.ended == 1);
   read_schedule(ctx, while_ok, &state);
   assert(state.runs == 1 && state.ended == 0 && state.next_run_ms > 0);
   wait_schedule(ctx, twice, &state);
   assert(state.runs == 2 && state.last_state == LFTP_API_JOB_DONE);

   // a time to come: nothing runs, and every parameter comes back in its place
   const long long at = static_cast<long long>(time(0)) + 3600;
   lftp_api_schedule_params_t p = at_once();
   p.at_sec = at;
   lftp_api_schedule_t *later = create_schedule(ctx, sleep_action(5), p);
   assert(later->params.at_sec == at && later->next_run_ms == at * 1000);
   p = repeat_params(5000, 7, LFTP_API_REPEAT_WHILE_OK);
   p.at_sec = at + 60;
   lftp_api_schedule_t *timed = create_schedule(ctx, sleep_action(5), p);
   assert(timed->params.repeat == 1 && timed->params.at_sec == at + 60 && timed->params.delay_ms == 5000);
   assert(timed->params.max_count == 7 && timed->params.stop == LFTP_API_REPEAT_WHILE_OK);
   assert(timed->next_run_ms == (at + 60) * 1000);
   (void)lftp_api_ctx_step(ctx);
   read_schedule(ctx, later->schedule_id, &state);
   assert(state.runs == 0 && state.last_state == -1);

   // all of them, in order of creation
   lftp_api_schedule_t *items = 0;
   assert(lftp_api_schedule_list(ctx, &items, &count) == LFTP_API_OK);
   assert(count == 6 && !strcmp(items[0].schedule_id, once->schedule_id));
   assert(!strcmp(items[1].schedule_id, twice) && !strcmp(items[5].schedule_id, timed->schedule_id));
   assert(!strcmp(items[5].label, "sleep 5ms") && items[5].params.max_count == 7);

   // delete: a run that goes on keeps the id
   char busy[64];
   create_schedule_id(ctx, sleep_action(3600000), at_once(), busy, sizeof(busy));
   (void)lftp_api_ctx_step(ctx);
   read_schedule(ctx, busy, &state);
   assert(state.runs == 1 && state.last_state == LFTP_API_JOB_RUNNING && state.next_run_ms == -1);
   assert(lftp_api_schedule_delete(ctx, busy) == LFTP_API_OK);
   assert(!strcmp(lftp_api_last_error_message(ctx), ""));
   assert(lftp_api_schedule_delete(ctx, busy) == LFTP_API_ERR_NOT_FOUND);
   run = get_job(ctx, state.last_job_id);
   assert(run->state == LFTP_API_JOB_RUNNING && !strcmp(run->schedule_id, busy));
   lftp_api_job_free(run);
   assert(lftp_api_job_kill(ctx, state.last_job_id) == LFTP_API_OK);

   // a killed run ends its schedule
   char killed[64];
   create_schedule_id(ctx, sleep_action(3600000), repeat_params(100, 0, LFTP_API_REPEAT_ALWAYS),
                      killed, sizeof(killed));
   (void)lftp_api_ctx_step(ctx);
   read_schedule(ctx, killed, &state);
   assert(lftp_api_job_kill(ctx, state.last_job_id) == LFTP_API_OK);
   read_schedule(ctx, killed, &state);
   assert(state.ended == 1 && state.last_state == LFTP_API_JOB_CANCELLED);

   // a kill that comes after the end of a run stops nothing: only a delete does
   char goes_on[64];
   create_schedule_id(ctx, sleep_action(10), repeat_params(3600000, 0, LFTP_API_REPEAT_ALWAYS),
                      goes_on, sizeof(goes_on));
   (void)lftp_api_ctx_step(ctx);
   read_schedule(ctx, goes_on, &state);
   usleep(20000);
   assert(lftp_api_job_kill(ctx, state.last_job_id) == LFTP_API_ERR_CONFLICT);
   read_schedule(ctx, goes_on, &state);
   assert(state.ended == 0 && state.last_state == LFTP_API_JOB_DONE && state.next_run_ms > 0);
   assert(lftp_api_schedule_delete(ctx, goes_on) == LFTP_API_OK);

   // copies stay valid without the context, which may hold a run that goes on
   create_schedule_id(ctx, sleep_action(3600000), at_once(), busy, sizeof(busy));
   (void)lftp_api_ctx_step(ctx);
   lftp_api_ctx_destroy(ctx);
   assert(!strcmp(once->label, "sleep 0s") && !strcmp(items[5].type, "sleep"));
   lftp_api_schedule_free(once);
   lftp_api_schedule_free(later);
   lftp_api_schedule_free(timed);
   lftp_api_schedule_array_free(items, 6);
}

// A schedule of a session: its label hides the password, and closing the session
// ends it.
static void test_m4_schedule_of_a_session()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   char sid[64];
   open_url(ctx, "ftp://u:S3ntinel@127.0.0.1:1/", sid, sizeof(sid));
   static const char *const secret_dir[] = { "x-S3ntinel" };
   lftp_api_schedule_t *s = create_schedule(ctx, mkdir_action(sid, secret_dir, 1),
                                            repeat_params(1000, 0, LFTP_API_REPEAT_ALWAYS));
   assert(!strcmp(s->type, "fs.mkdir") && !strcmp(s->session_id, sid));
   assert(contains(s->label, "mkdir") && contains(s->label, "***") && !contains(s->label, "S3ntinel"));
   assert(lftp_api_events_enable(ctx, LFTP_API_EVENT_JOB_CREATED, 0) == LFTP_API_OK);
   (void)lftp_api_ctx_step(ctx);
   schedule_state state;
   read_schedule(ctx, s->schedule_id, &state);
   assert(state.runs == 1 && state.last_state == LFTP_API_JOB_RUNNING);
   // the event of the run's creation carries its label
   lftp_api_event_t *events = 0;
   size_t count = 0;
   unsigned long long next = 0, lost = 0;
   assert(lftp_api_events_read(ctx, 0, LFTP_API_EVENT_JOB_CREATED, 0, &events, &count, &next, &lost)
          == LFTP_API_OK);
   assert(count == 1 && !strcmp(events[0].subject_id, state.last_job_id));
   assert(contains(events[0].text, "***") && !contains(events[0].text, "S3ntinel"));
   lftp_api_event_array_free(events, count);
   assert(lftp_api_session_close(ctx, sid, 1) == LFTP_API_OK);
   read_schedule(ctx, s->schedule_id, &state);
   assert(state.ended == 1 && state.last_state == LFTP_API_JOB_CANCELLED);
   lftp_api_schedule_free(s);
   lftp_api_ctx_destroy(ctx);
}

// ---------------------------------------------------------------------------
// Milestone 4: events
// ---------------------------------------------------------------------------

struct event_read {
   lftp_api_event_t *events;
   size_t count;
   unsigned long long next, lost;
};

static event_read read_events(lftp_api_ctx_t *ctx, unsigned long long after, unsigned mask, long max_count)
{
   event_read r;
   r.events = 0;
   r.count = 7;
   r.next = r.lost = 7;
   assert(lftp_api_events_read(ctx, after, mask, max_count, &r.events, &r.count, &r.next, &r.lost)
          == LFTP_API_OK);
   assert((r.count > 0) == (r.events != 0));
   for(size_t i = 0; i < r.count; i++)
      assert(r.events[i].subject_id != 0 && r.events[i].text != 0 && r.events[i].job_type != 0);
   return r;
}

static void free_events(event_read &r)
{
   lftp_api_event_array_free(r.events, r.count);
}

static void check_event(const lftp_api_event_t &e, lftp_api_event_type_t type, const char *subject,
                        const char *text, const char *job_type = "")
{
   assert(e.type == type && !strcmp(e.subject_id, subject) && !strcmp(e.text, text));
   assert(!strcmp(e.job_type, job_type));
}

// A read that is refused: every output is zeroed.
static void check_bad_read(lftp_api_ctx_t *ctx, unsigned long long after, unsigned mask, long max_count)
{
   static lftp_api_event_t dummy;
   lftp_api_event_t *events = &dummy;
   size_t count = 7;
   unsigned long long next = 7, lost = 7;
   assert(lftp_api_events_read(ctx, after, mask, max_count, &events, &count, &next, &lost)
          == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(events == 0 && count == 0 && next == 0 && lost == 0);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
}

static void test_m4_event_null_guards_and_free_helpers()
{
   static lftp_api_event_t dummy;
   lftp_api_event_t *events = &dummy;
   size_t count = 7;
   unsigned long long next = 7, lost = 7;

   assert(lftp_api_events_enable(0, LFTP_API_EVENT_ALL, 0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_events_disable(0) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_events_read(0, 0, LFTP_API_EVENT_ALL, 0, &events, &count, &next, &lost)
          == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(events == 0 && count == 0 && next == 0 && lost == 0);

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   // each output NULL in turn: refused, and the others are zeroed
   for(int i = 0; i < 4; i++) {
      events = &dummy;
      count = 7;
      next = lost = 7;
      assert(lftp_api_events_read(ctx, 0, LFTP_API_EVENT_ALL, 0, i == 0 ? 0 : &events, i == 1 ? 0 : &count,
                                  i == 2 ? 0 : &next, i == 3 ? 0 : &lost) == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(i == 0 || events == 0);
      assert(i == 1 || count == 0);
      assert(i == 2 || next == 0);
      assert(i == 3 || lost == 0);
      assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   }
   // none of the three seals
   event_read r = read_events(ctx, 0, LFTP_API_EVENT_ALL, 0);
   assert(r.count == 0 && r.next == 0 && r.lost == 0);
   assert(!strcmp(lftp_api_last_error_message(ctx), ""));
   assert(lftp_api_events_enable(ctx, LFTP_API_EVENT_ALL, 0) == LFTP_API_OK);
   assert(lftp_api_events_disable(ctx) == LFTP_API_OK);
   assert(!is_sealed(ctx));
   lftp_api_ctx_destroy(ctx);

   lftp_api_event_array_free(0, 0);
   lftp_api_event_array_free(0, 5);
}

static void test_m4_event_refusals()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   const unsigned masks[] = { 0, LFTP_API_EVENT_ALL + 1, LFTP_API_EVENT_JOB_CREATED | (1u << 20), ~0u };
   const long intervals[] = { -1, 1, 249, 10001 };
   for(int i = 0; i < 4; i++) {
      assert(lftp_api_events_enable(ctx, masks[i], 0) == LFTP_API_ERR_INVALID_ARGUMENT);
      assert(strlen(lftp_api_last_error_message(ctx)) > 0);
      assert(lftp_api_events_enable(ctx, LFTP_API_EVENT_ALL, intervals[i]) == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   char qid[64];
   create_queue(ctx, 0, 0, 1, qid, sizeof(qid));
   event_read r = read_events(ctx, 0, LFTP_API_EVENT_ALL, 0);
   assert(r.count == 0 && r.next == 0);   // a refusal records nothing

   // a refused enable changes neither argument: the mask stays
   assert(lftp_api_events_enable(ctx, LFTP_API_EVENT_JOB_CREATED, 250) == LFTP_API_OK);
   assert(lftp_api_events_enable(ctx, LFTP_API_EVENT_QUEUE_UPDATED, 249) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_events_enable(ctx, 0, 10000) == LFTP_API_ERR_INVALID_ARGUMENT);
   char id[64];
   add_item(ctx, qid, sleep_action(0), -1, id, sizeof(id));
   r = read_events(ctx, 0, LFTP_API_EVENT_ALL, 0);
   assert(r.count == 1 && r.next == 1);
   check_event(r.events[0], LFTP_API_EVENT_JOB_CREATED, id, "sleep 0s", "sleep");
   free_events(r);
   assert(lftp_api_events_enable(ctx, LFTP_API_EVENT_ALL, 10000) == LFTP_API_OK);

   check_bad_read(ctx, 0, 0, 0);
   check_bad_read(ctx, 0, LFTP_API_EVENT_ALL + 1, 0);
   check_bad_read(ctx, 0, LFTP_API_EVENT_ALL, -1);
   check_bad_read(ctx, 0, LFTP_API_EVENT_ALL, 10001);
   check_bad_read(ctx, 2, LFTP_API_EVENT_ALL, 0);
   check_bad_read(ctx, ~0ull, LFTP_API_EVENT_ALL, 0);
   r = read_events(ctx, 1, LFTP_API_EVENT_ALL, 10000);
   assert(r.count == 0 && r.next == 1 && r.lost == 0);
   lftp_api_ctx_destroy(ctx);
}

// A whole life in C: record, read with a cursor, disable, record again.
static void test_m4_event_life()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   assert(lftp_api_events_enable(ctx, LFTP_API_EVENT_ALL, 0) == LFTP_API_OK);
   char qid[64], id[64];
   create_queue(ctx, "q", 1, 1, qid, sizeof(qid));
   assert(lftp_api_settings_set(ctx, "net:timeout", 0, "77") == LFTP_API_OK);
   add_item(ctx, qid, sleep_action(0), -1, id, sizeof(id));

   event_read all = read_events(ctx, 0, LFTP_API_EVENT_ALL, 0);
   assert(all.count == 4 && all.next == 4 && all.lost == 0);
   check_event(all.events[0], LFTP_API_EVENT_QUEUE_UPDATED, qid, "created");
   check_event(all.events[1], LFTP_API_EVENT_SETTING_CHANGED, "net:timeout", "");
   check_event(all.events[2], LFTP_API_EVENT_JOB_CREATED, id, "sleep 0s", "sleep");
   check_event(all.events[3], LFTP_API_EVENT_QUEUE_UPDATED, qid, "item_added");
   for(size_t i = 0; i < all.count; i++) {
      const lftp_api_event_t &e = all.events[i];
      assert(e.seq == i + 1 && e.time_ms > 0);
      assert(e.bytes_done == -1 && e.bytes_total == -1 && e.rate_bps == -1 && e.eta_sec == -1);
      assert(e.items_done == -1);
   }
   assert(all.events[0].items_total == 0 && all.events[3].items_total == 1);
   assert(all.events[1].items_total == -1 && all.events[2].items_total == -1);

   // a full answer stops the cursor at its last event
   event_read r = read_events(ctx, 0, LFTP_API_EVENT_ALL, 1);
   assert(r.count == 1 && r.next == 1);
   free_events(r);
   // the types left out are passed over
   r = read_events(ctx, 0, LFTP_API_EVENT_QUEUE_UPDATED, 0);
   assert(r.count == 2 && r.next == 4 && r.events[1].seq == 4);
   free_events(r);

   // run the item and follow it with the cursor
   assert(lftp_api_queue_start(ctx, qid) == LFTP_API_OK);
   lftp_api_job_t *job = wait_job(ctx, id);
   assert(job->state == LFTP_API_JOB_DONE);
   lftp_api_job_free(job);
   r = read_events(ctx, all.next, LFTP_API_EVENT_ALL, 0);
   assert(r.count == 5 && r.next == 9 && r.lost == 0);
   check_event(r.events[0], LFTP_API_EVENT_QUEUE_UPDATED, qid, "started");
   check_event(r.events[1], LFTP_API_EVENT_JOB_STATE_CHANGED, id, "running", "sleep");
   check_event(r.events[2], LFTP_API_EVENT_QUEUE_UPDATED, qid, "item_removed");
   check_event(r.events[3], LFTP_API_EVENT_JOB_STATE_CHANGED, id, "done", "sleep");
   check_event(r.events[4], LFTP_API_EVENT_JOB_COMPLETED, id, "", "sleep");
   free_events(r);

   // disable drops what is stored; the numbers go on
   assert(lftp_api_events_disable(ctx) == LFTP_API_OK);
   r = read_events(ctx, 0, LFTP_API_EVENT_ALL, 0);
   assert(r.count == 0 && r.next == 9 && r.lost == 9);
   r = read_events(ctx, 7, LFTP_API_EVENT_QUEUE_UPDATED, 0);
   assert(r.count == 0 && r.next == 9 && r.lost == 2);   // of every type
   r = read_events(ctx, 9, LFTP_API_EVENT_ALL, 0);
   assert(r.count == 0 && r.next == 9 && r.lost == 0);
   assert(lftp_api_queue_freeze(ctx, qid) == LFTP_API_OK);   // not recorded
   assert(lftp_api_events_enable(ctx, LFTP_API_EVENT_QUEUE_UPDATED, 500) == LFTP_API_OK);
   assert(lftp_api_queue_delete(ctx, qid) == LFTP_API_OK);
   r = read_events(ctx, 9, LFTP_API_EVENT_ALL, 0);
   assert(r.count == 1 && r.next == 10 && r.events[0].seq == 10);
   check_event(r.events[0], LFTP_API_EVENT_QUEUE_UPDATED, qid, "deleted");

   assert(lftp_api_settings_unset(ctx, "net:timeout", 0) == LFTP_API_OK);
   lftp_api_ctx_destroy(ctx);
   // copies stay valid without the context
   assert(!strcmp(all.events[1].subject_id, "net:timeout") && !strcmp(r.events[0].text, "deleted"));
   free_events(all);
   free_events(r);
}

// A job that fails: its events carry the error and the count of items.
static void test_m4_event_failed_job()
{
   char root[256], made[300];
   make_sandbox(root, sizeof(root));
   join_path(made, sizeof(made), root, "d");
   assert(mkdir(made, 0700) == 0);
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   set_local_root(ctx, root);
   char sid[64], id[64];
   open_file_session(ctx, root, sid, sizeof(sid));
   assert(lftp_api_events_enable(ctx, LFTP_API_EVENT_JOB_STATE_CHANGED | LFTP_API_EVENT_JOB_FAILED, 0)
          == LFTP_API_OK);
   lftp_api_job_t *job = start_job(ctx, mkdir_action(sid, one_dir, 1));   // it exists
   copy_text(id, sizeof(id), job->job_id);
   lftp_api_job_free(job);
   job = wait_job(ctx, id);
   assert(job->state == LFTP_API_JOB_FAILED);
   event_read r = read_events(ctx, 0, LFTP_API_EVENT_ALL, 0);
   assert(r.count == 3 && r.lost == 0);
   check_event(r.events[0], LFTP_API_EVENT_JOB_STATE_CHANGED, id, "running", "fs.mkdir");
   check_event(r.events[1], LFTP_API_EVENT_JOB_STATE_CHANGED, id, "failed", "fs.mkdir");
   check_event(r.events[2], LFTP_API_EVENT_JOB_FAILED, id, job->error_message, "fs.mkdir");
   assert(r.events[2].items_done == 1 && r.events[2].items_total == -1);
   free_events(r);
   lftp_api_job_free(job);
   lftp_api_ctx_destroy(ctx);
   assert(rmdir(made) == 0 && rmdir(root) == 0);
}

// What a C caller sees of the session rules: a bookmark's login and its port, the
// length of strings and the limit on sessions.
static void test_session_limits_c_abi()
{
   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);
   assert(lftp_api_policy_allow_tls_trust_mutation(ctx, 1) == LFTP_API_OK);   // bmk:auto-sync
   assert(lftp_api_settings_set(ctx, "bmk:auto-sync", 0, "no") == LFTP_API_OK);
   assert(lftp_api_bookmark_set(ctx, "c-abi-port", "ftp://alice:s3cr3t@127.0.0.1:2121/", 1) == LFTP_API_OK);

   lftp_api_session_open_params_t p;
   lftp_api_session_info_t *info = 0;
   memset(&p, 0, sizeof(p));
   p.url_or_host = "c-abi-port";
   p.port = "2122";
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(info == 0);
   assert(!strcmp(lftp_api_last_error_message(ctx), "a bookmark's login can only be used with its own port"));
   assert(lftp_api_bookmark_delete(ctx, "c-abi-port") == LFTP_API_OK);

   char longer[4098];
   memset(longer, 'a', 4097);
   longer[4097] = 0;
   assert(lftp_api_session_get(ctx, longer, &info) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(info == 0);
   assert(lftp_api_session_close(ctx, longer, 1) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_slot_delete(ctx, longer) == LFTP_API_ERR_INVALID_ARGUMENT);
   lftp_api_slot_entry_t *entry = 0;
   assert(lftp_api_slot_set_url(ctx, "c-abi-long", longer, &entry) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(entry == 0);

   memset(&p, 0, sizeof(p));
   p.url_or_host = "127.0.0.1";
   p.proto = "ftp";
   for(int i = 0; i < 64; i++) {
      assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_OK);
      lftp_api_session_info_free(info);
      info = 0;
   }
   assert(lftp_api_session_open(ctx, &p, &info) == LFTP_API_ERR_RATE_LIMITED);
   assert(info == 0);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);
   lftp_api_ctx_destroy(ctx);
}

int main(int argc, char **argv)
{
   private_home(argv);
   static char fallback_prog[] = "api-c-abi";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   if(argc == 3 && !strcmp(argv[1], "--unreadable"))
      return m3_unreadable_child(argv[2]);
   char *self = realpath(program_name, 0);
   assert(self != 0);
   copy_text(self_path, sizeof(self_path), self);
   free(self);

   test_null_guards_and_free_helpers();
   test_no_local_folder_until_added();
   test_policy_system_and_crud();
   test_auto_seal_on_operational_calls();
   test_debug_level_needs_the_trust_switch();
   test_login_routing_switch();
   test_m2_null_guards_and_free_helpers();
   test_m2_sessions_slots_scache_c_abi();
   test_m2_bookmarks_aliases_cache_null_guards();
   test_m2_outputs_zeroed_on_refusal();
   test_m2_bookmarks_aliases_cache_c_abi();
   test_m2_ctx_destroy_collects_deleted_tasks();
   test_m2_step_ticks_verification_to_error();
   test_m3_null_guards_and_free_helpers();
   test_m3_read_operations();
   test_m3_running_operation_controls();
   test_m3_session_calls_release_operations();
   test_m3_destroy_with_running_operations();
   test_m3_item_errors();
   test_m3_tree_operations();
   test_m3_mutation_null_guards();
   test_m3_zeroed_params_are_harmless();
   test_m3_cat_and_mutations();
   test_m3_cat_keeps_bytes();
   test_m3_entry_path_follows_cd();
   test_m3_verified_login_cancels_at_once();
   test_m3_destroy_with_every_kind_running();
   test_m4_job_null_guards_and_free_helpers();
   test_m4_job_controls_seal();
   test_m4_job_start_refusals();
   test_m4_sleep_job_life();
   test_m4_job_kill_suspend_resume();
   test_m4_fs_job_owns_its_operation();
   test_m4_fs_job_errors_hold_no_password();
   test_m4_fs_job_results();
   test_m4_session_calls_cancel_jobs();
   test_m4_destroy_with_jobs();
   test_m4_queue_null_guards_and_free_helpers();
   test_m4_queue_calls_seal();
   test_m4_queue_refusals();
   test_m4_queue_life();
   test_m4_queue_names_hold_no_password();
   test_m4_queue_fs_items();
   test_m4_schedule_null_guards_and_free_helpers();
   test_m4_schedule_calls_seal();
   test_m4_schedule_refusals();
   test_m4_schedule_life();
   test_m4_schedule_of_a_session();
   test_m4_event_null_guards_and_free_helpers();
   test_m4_event_refusals();
   test_m4_event_life();
   test_m4_event_failed_job();
   test_session_limits_c_abi();
   return 0;
}
