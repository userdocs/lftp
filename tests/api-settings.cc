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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "ResMgr.h"
#include "bookmark.h"
#include "api/ApiPolicy.h"
#include "api/SettingsService.h"

char *program_name;

// defined in FileSetOutput.cc; referencing it links that object so "cmd:time-style" is registered
extern ResDecl res_time_style;

static const lftp_api::ApiSettingSchema *find_schema(
   const xarray_p<lftp_api::ApiSettingSchema> &schema, const char *name)
{
   for(int i = 0; i < schema.count(); i++) {
      if(!strcmp(schema[i]->name, name))
         return schema[i];
   }
   return 0;
}

static const lftp_api::ApiSettingEntry *find_entry(
   const xarray_p<lftp_api::ApiSettingEntry> &entries, const char *name, const char *closure)
{
   for(int i = 0; i < entries.count(); i++) {
      if(!strcmp(entries[i]->name, name) && !xstrcmp(entries[i]->closure, closure))
         return entries[i];
   }
   return 0;
}

static void test_schema_and_crud()
{
   using namespace lftp_api;
   ApiPolicy policy;
   policy.Seal();
   SettingsService svc(policy);

   xarray_p<ApiSettingSchema> schema;
   assert(svc.ListSchema(schema).ok());
   assert(schema.count() > 50);

   // Aliases must be excluded from schema; value_type and closure metadata must match ResMgr
   assert(find_schema(schema, "xfer:log-file") == 0);
   const ApiSettingSchema *s_retries = find_schema(schema, "net:max-retries");
   assert(s_retries != 0);
   assert(!strcmp(s_retries->value_type, "unumber"));
   assert(s_retries->tier == LFTP_API_TIER_1_SAFE);
   assert(s_retries->writable);
   assert(s_retries->accepts_closure);
   assert(!s_retries->requires_closure);

   const ApiSettingSchema *s_bool = find_schema(schema, "ftp:auto-passive-mode");
   assert(s_bool != 0 && !strcmp(s_bool->value_type, "bool"));
   const ApiSettingSchema *s_tri = find_schema(schema, "ftp:use-pret");
   assert(s_tri != 0 && !strcmp(s_tri->value_type, "tri_bool"));
   const ApiSettingSchema *s_float = find_schema(schema, "net:reconnect-interval-multiplier");
   assert(s_float != 0 && !strcmp(s_float->value_type, "float"));
   const ApiSettingSchema *s_time = find_schema(schema, "net:timeout");
   assert(s_time != 0 && !strcmp(s_time->value_type, "time_interval"));
   const ApiSettingSchema *s_range = find_schema(schema, "ftp:port-range");
   assert(s_range != 0 && !strcmp(s_range->value_type, "range"));
   const ApiSettingSchema *s_regex = find_schema(schema, "ftp:too-many-re");
   assert(s_regex != 0 && !strcmp(s_regex->value_type, "eregexp"));
   const ApiSettingSchema *s_ipv4 = find_schema(schema, "ftp:port-ipv4");
   assert(s_ipv4 != 0 && !strcmp(s_ipv4->value_type, "ipv4"));
   const ApiSettingSchema *s_pair = find_schema(schema, "net:limit-rate");
   assert(s_pair != 0 && !strcmp(s_pair->value_type, "unumber_pair"));
   const ApiSettingSchema *s_charset = find_schema(schema, "ftp:charset");
   assert(s_charset != 0 && !strcmp(s_charset->value_type, "charset"));
   const ApiSettingSchema *s_path = find_schema(schema, "ssl:ca-file");
   assert(s_path != 0 && !strcmp(s_path->value_type, "path"));
   assert(s_path->tier == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(!s_path->writable);
   assert(!s_path->accepts_closure);
   const ApiSettingSchema *s_str = find_schema(schema, "ftp:anon-user");
   assert(s_str != 0 && !strcmp(s_str->value_type, "string"));
   const ApiSettingSchema *s_dns_name = find_schema(schema, "dns:name");
   assert(s_dns_name != 0);
   assert(s_dns_name->accepts_closure);
   assert(s_dns_name->requires_closure);
   const ApiSettingSchema *s_sftp_prog = find_schema(schema, "sftp:connect-program");
   assert(s_sftp_prog != 0);
   assert(s_sftp_prog->tier == LFTP_API_TIER_3_HOST_EXEC);
   assert(!s_sftp_prog->writable);

   // Closure-scoped set, get, unset
   assert(svc.Set("net:max-retries", "mirror.example.org", "7").ok());
   ApiSettingEntry entry;
   assert(svc.Get("net:max-retries", "mirror.example.org", &entry).ok());
   assert(!strcmp(entry.name, "net:max-retries"));
   assert(entry.closure.get() != 0 && !strcmp(entry.closure, "mirror.example.org"));
   assert(!strcmp(entry.effective_value, "7"));
   assert(!strcmp(entry.default_value, "1000"));
   assert(entry.is_overridden);
   assert(entry.writable);
   assert(entry.tier == LFTP_API_TIER_1_SAFE);

   // Global remains default ("1000"), and empty-string closure normalizes to null global closure
   ApiSettingEntry global_entry;
   assert(svc.Get("net:max-retries", 0, &global_entry).ok());
   assert(global_entry.closure.get() == 0);
   assert(!strcmp(global_entry.effective_value, "1000"));
   assert(!global_entry.is_overridden);

   ApiSettingEntry empty_closure_entry;
   assert(svc.Get("net:max-retries", "", &empty_closure_entry).ok());
   assert(empty_closure_entry.closure.get() == 0);
   assert(!strcmp(empty_closure_entry.effective_value, "1000"));

   // List(false) includes overrides only; List(true) includes overrides and defaults
   xarray_p<ApiSettingEntry> overrides;
   assert(svc.List(false, overrides).ok());
   assert(find_entry(overrides, "net:max-retries", "mirror.example.org") != 0);
   assert(find_entry(overrides, "ftp:anon-user", 0) == 0);

   xarray_p<ApiSettingEntry> all_entries;
   assert(svc.List(true, all_entries).ok());
   assert(all_entries.count() > 50);
   const ApiSettingEntry *ov = find_entry(all_entries, "net:max-retries", "mirror.example.org");
   assert(ov != 0 && ov->is_overridden && !strcmp(ov->effective_value, "7"));
   const ApiSettingEntry *def_anon = find_entry(all_entries, "ftp:anon-user", 0);
   assert(def_anon != 0 && !def_anon->is_overridden && !strcmp(def_anon->effective_value, "anonymous"));

   assert(svc.Unset("net:max-retries", "mirror.example.org").ok());
   assert(svc.Get("net:max-retries", "mirror.example.org", &entry).ok());
   assert(!strcmp(entry.effective_value, "1000"));
   assert(!entry.is_overridden);

   // Closure constraints and lookup error mapping
   assert(svc.Set("net:no-proxy", "example.org", "localhost").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Unset("net:no-proxy", "example.org").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Set("dns:name", 0, "127.0.0.1").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Unset("dns:name", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Set("dns:name", "custom.local", "127.0.0.1").ok());
   assert(svc.Unset("dns:name", "custom.local").ok());

   assert(svc.Get("no:such-setting-xyz", 0, &entry).code == LFTP_API_ERR_NOT_FOUND);
   assert(svc.Get("net:limit", 0, &entry).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Get("", 0, &entry).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Get(0, 0, &entry).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Get("net:max-retries", 0, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Set("net:max-retries", 0, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

   all_entries.truncate();
   overrides.truncate();
   schema.truncate();
}

static void test_review_focus_security_guards()
{
   using namespace lftp_api;
   ApiPolicy policy;
   policy.Seal();
   SettingsService svc(policy);

   // Review Focus #1: ftp:proxy with username and NO password must NOT call GetPass() on /dev/tty
   assert(svc.Set("ftp:proxy", 0, "ftp://alice@proxy.example.com:2121").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Set("ftp:proxy", 0, "alice@proxy.example.com:2121").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Set("ftp:proxy", 0, "http://alice@proxy.example.com:2121").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Set("ftp:proxy", 0, "ftp://@proxy.example.com:2121").code == LFTP_API_ERR_INVALID_ARGUMENT);

   // ftp:proxy WITH password succeeds and Review Focus #5 redacts password on Get/List
   assert(svc.Set("ftp:proxy", 0, "ftp://alice:Secret99@proxy.example.com:2121").ok());
   ApiSettingEntry proxy_entry;
   assert(svc.Get("ftp:proxy", 0, &proxy_entry).ok());
   assert(strstr(proxy_entry.effective_value, "Secret99") == 0);
   assert(strstr(proxy_entry.effective_value, "alice:***@proxy.example.com:2121") != 0);

   xarray_p<ApiSettingEntry> overrides;
   assert(svc.List(false, overrides).ok());
   const ApiSettingEntry *listed_proxy = find_entry(overrides, "ftp:proxy", 0);
   assert(listed_proxy != 0);
   assert(strstr(listed_proxy->effective_value, "Secret99") == 0);
   assert(strstr(listed_proxy->effective_value, "alice:***@proxy.example.com:2121") != 0);
   assert(svc.Unset("ftp:proxy", 0).ok());

   // Secret setting redaction on Get and List
   assert(svc.Set("http:authorization", 0, "Basic dXNlcjpwYXNz").ok());
   ApiSettingEntry auth_entry;
   assert(svc.Get("http:authorization", 0, &auth_entry).ok());
   assert(!strcmp(auth_entry.effective_value, "***"));
   assert(svc.List(false, overrides).ok());
   const ApiSettingEntry *listed_auth = find_entry(overrides, "http:authorization", 0);
   assert(listed_auth != 0 && !strcmp(listed_auth->effective_value, "***"));
   assert(svc.Unset("http:authorization", 0).ok());

   // Review Focus #2: abbreviated name ("sftp:conn") and alias ("xfer:log-file" / "xfer:log_file") cannot bypass Tier 2/3 blocklist
   assert(svc.Set("sftp:conn", 0, "/bin/sh").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.Set("xfer:log-file", 0, "/tmp/hijack.log").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.Set("xfer:log_file", 0, "/tmp/hijack.log").code == LFTP_API_ERR_POLICY_DENIED);

   // Alias targeting a Tier 1 setting with closure ("xfer:log" -> "log:enabled/xfer") resolves canonically
   assert(svc.Set("xfer:log", 0, "no").ok());
   ApiSettingEntry log_entry;
   assert(svc.Get("xfer:log", 0, &log_entry).ok());
   assert(!strcmp(log_entry.name, "log:enabled"));
   assert(log_entry.closure.get() != 0 && !strcmp(log_entry.closure, "xfer"));
   assert(!strcmp(log_entry.effective_value, "no"));
   assert(svc.Set("log:enabled", "xfer", "yes").ok());

   // Review Focus #3: blocked FileExecutable / FileReadable settings must return POLICY_DENIED before probing host filesystem
   ApiStatus probe = svc.Set("xfer:verify-command", 0, "/nonexistent/secret/probe/binary");
   assert(probe.code == LFTP_API_ERR_POLICY_DENIED);
   assert(strstr(probe.message, "No such file") == 0);

   ApiStatus ca_probe = svc.Set("ssl:ca-file", 0, "/nonexistent/secret/probe/ca.pem");
   assert(ca_probe.code == LFTP_API_ERR_POLICY_DENIED);
   assert(strstr(ca_probe.message, "No such file") == 0);

   // Unset on Tier 2/3 blocked settings must also be denied by policy
   assert(svc.Unset("sftp:connect-program", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.Unset("ssl:ca-file", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.Unset("xfer:log-file", 0).code == LFTP_API_ERR_POLICY_DENIED);

   // Path confinement for xfer:destination-directory
   assert(svc.Set("xfer:destination-directory", 0, "/etc").code == LFTP_API_ERR_POLICY_DENIED);

   overrides.truncate();
}

static void test_atomic_batch_rollback()
{
   using namespace lftp_api;
   ApiPolicy policy;
   policy.Seal();
   SettingsService svc(policy);

   assert(svc.ApplyBatch(0, 0).ok());
   assert(svc.ApplyBatch(0, 1).code == LFTP_API_ERR_INVALID_ARGUMENT);
   ApiSettingMutation dummy;
   assert(svc.ApplyBatch(&dummy, -1).code == LFTP_API_ERR_INVALID_ARGUMENT);

   // Policy failure in batch rolls back / prevents earlier mutations
   assert(svc.Set("net:max-retries", 0, "12").ok());
   ApiSettingMutation batch[2];
   batch[0].name.set("net:max-retries");
   batch[0].value.set("42");
   batch[1].name.set("sftp:connect-program"); // Tier 3 denied -> triggers rollback / pre-validation denial
   batch[1].value.set("/bin/false");

   ApiStatus st = svc.ApplyBatch(batch, 2);
   assert(st.code == LFTP_API_ERR_POLICY_DENIED);

   ApiSettingEntry after;
   assert(svc.Get("net:max-retries", 0, &after).ok());
   assert(!strcmp(after.effective_value, "12"));

   // Phase 2 validator failure must roll back:
   // - pre-existing secret & proxy URL overrides with raw (unredacted) values
   // - duplicate keys modified multiple times in the same batch in reverse order
   // - previously unset closure overrides back to unset
   assert(svc.Set("http:authorization", 0, "Basic c2VjcmV0").ok());
   assert(svc.Set("ftp:proxy", 0, "ftp://alice:RawSecret1@proxy.example.com:2121").ok());

   ApiSettingMutation rollback_batch[6];
   rollback_batch[0].name.set("http:authorization");
   rollback_batch[0].value.set("Bearer temp-token");
   rollback_batch[1].name.set("ftp:proxy");
   rollback_batch[1].value.set("ftp://bob:OtherPass2@proxy2.example.com:2121");
   rollback_batch[2].name.set("net:max-retries");
   rollback_batch[2].value.set("55");
   rollback_batch[3].name.set("net:max-retries");
   rollback_batch[3].value.set("88");
   rollback_batch[4].name.set("net:timeout");
   rollback_batch[4].closure.set("batch.example.org");
   rollback_batch[4].value.set("90s");
   rollback_batch[5].name.set("net:timeout");
   rollback_batch[5].value.set("not-a-time-interval");

   ApiStatus rb_st = svc.ApplyBatch(rollback_batch, 6);
   assert(rb_st.code == LFTP_API_ERR_INVALID_ARGUMENT);

   // Verify duplicate key reverted to original "12"
   assert(svc.Get("net:max-retries", 0, &after).ok());
   assert(!strcmp(after.effective_value, "12"));

   // Verify previously-unset closure override was removed on rollback
   ApiSettingEntry timeout_entry;
   assert(svc.Get("net:timeout", "batch.example.org", &timeout_entry).ok());
   assert(!timeout_entry.is_overridden);

   // Verify secret and proxy URL raw values in ResMgr were NOT overwritten with "***"
   const char *raw_auth = ResMgr::Query("http:authorization", 0);
   assert(raw_auth != 0 && !strcmp(raw_auth, "Basic c2VjcmV0"));
   const char *raw_proxy = ResMgr::Query("ftp:proxy", 0);
   assert(raw_proxy != 0 && !strcmp(raw_proxy, "ftp://alice:RawSecret1@proxy.example.com:2121"));

   // Successful batch with unset=true and null value
   ApiSettingMutation cleanup_batch[3];
   cleanup_batch[0].name.set("http:authorization");
   cleanup_batch[0].unset = true;
   cleanup_batch[1].name.set("ftp:proxy"); // value is null -> unset
   cleanup_batch[2].name.set("net:max-retries");
   cleanup_batch[2].value.set("19");
   assert(svc.ApplyBatch(cleanup_batch, 3).ok());

   assert(svc.Get("http:authorization", 0, &after).ok());
   assert(!after.is_overridden);
   assert(svc.Get("ftp:proxy", 0, &after).ok());
   assert(!after.is_overridden);
   assert(svc.Get("net:max-retries", 0, &after).ok());
   assert(after.is_overridden && !strcmp(after.effective_value, "19"));

   assert(svc.Unset("net:max-retries", 0).ok());
}

static void test_unlocked_tier2_policy()
{
   using namespace lftp_api;
   ApiPolicy policy;
   assert(policy.SetAllowTlsTrustMutation(true).ok());
   policy.Seal();
   SettingsService svc(policy);

   ApiSettingEntry entry;
   assert(svc.Get("ssl:verify-certificate", 0, &entry).ok());
   assert(entry.tier == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(entry.writable);

   assert(svc.Set("ssl:verify-certificate", 0, "no").ok());
   assert(svc.Get("ssl:verify-certificate", 0, &entry).ok());
   assert(!strcmp(entry.effective_value, "no"));
   assert(svc.Unset("ssl:verify-certificate", 0).ok());

   // Tier 3 remains blocked
   assert(svc.Set("sftp:connect-program", 0, "/bin/false").code == LFTP_API_ERR_POLICY_DENIED);

   // The FISH end marker is a Tier 2 setting, also under a shortened name.
   ApiPolicy closed;
   closed.Seal();
   SettingsService guarded(closed);
   assert(guarded.Set("fish:use-list-marker", 0, "no").code == LFTP_API_ERR_POLICY_DENIED);
   assert(guarded.Set("fish:use-list", "host", "no").code == LFTP_API_ERR_POLICY_DENIED);
   assert(guarded.Unset("fish:use-list-marker", 0).code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.Get("fish:use-list-marker", 0, &entry).ok());
   assert(entry.tier == LFTP_API_TIER_2_SENSITIVE_FS_TLS && !strcmp(entry.effective_value, "yes"));
}

static void test_proxy_settings_refuse_bookmark_and_slot_references()
{
   using namespace lftp_api;
   ApiPolicy policy;
   policy.Seal();
   SettingsService svc(policy);
   // a bookmark that names itself: ParsedURL expansion recurses without end
   lftp_bookmarks.Add("loop", "bm:loop");

   static const char *const names[] = {"http:proxy", "https:proxy", "hftp:proxy", "ftp:proxy"};
   static const char *const values[] = {
      "bm:loop", "BM:loop", "Bm://loop", "bm:loop/x", " bm:loop", "slot:main", "SLOT:main", "slot://main/x"
   };
   for(size_t n = 0; n < sizeof(names) / sizeof(names[0]); n++) {
      for(size_t v = 0; v < sizeof(values) / sizeof(values[0]); v++) {
         ApiStatus st = svc.Set(names[n], 0, values[v]);
         assert(st.code == LFTP_API_ERR_POLICY_DENIED);
         assert(!strstr(st.message.get(), "loop") && !strstr(st.message.get(), "main"));

         ApiSettingMutation item[2];
         item[0].name.set("net:max-retries");
         item[0].value.set("9");
         item[1].name.set(names[n]);
         item[1].value.set(values[v]);
         assert(svc.ApplyBatch(item, 2).code == LFTP_API_ERR_POLICY_DENIED);
      }
   }
   // nothing was applied
   ApiSettingEntry e;
   assert(svc.Get("http:proxy", 0, &e).ok());
   assert(!e.is_overridden);
   assert(svc.Get("net:max-retries", 0, &e).ok());
   assert(strcmp(e.effective_value, "9") != 0);

   // ordinary proxies and a bookmark-like word that is not a prefix still work
   assert(svc.Set("http:proxy", 0, "http://proxy.example.com:3128").ok());
   assert(svc.Set("http:proxy", 0, "bmx.example.com:3128").ok());
   assert(svc.Unset("http:proxy", 0).ok());
   lftp_bookmarks.Remove("loop");
}

static void test_destination_directory_requires_absolute_path()
{
   using namespace lftp_api;
   char tmpl[] = "/tmp/lftp-api-dd-XXXXXX";
   char *dir = mkdtemp(tmpl);
   assert(dir != 0);
   char *canon = realpath(dir, 0);
   assert(canon != 0);
   xstring sub;
   sub.setf("%s/sub", canon);
   assert(mkdir(sub, 0700) == 0);

   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(canon).ok());
   policy.Seal();
   SettingsService svc(policy);

   // the CLI reads the stored value as a URL or expands "~", so a relative name that
   // resolves inside the allowed root (the cwd) must still be refused
   char *saved_cwd = getcwd(0, 0);
   assert(saved_cwd != 0);
   assert(chdir(canon) == 0);

   static const char *const bad[] = {
      "file:/etc", "file:sub", "ftp://host/x", "bm:loop", "slot:x", "~/x", "~root", "sub", "./sub", " /etc", "x"
   };
   for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
      ApiStatus st = svc.Set("xfer:destination-directory", 0, bad[i]);
      if(st.code != LFTP_API_ERR_INVALID_ARGUMENT) {
         (void)fprintf(stderr, "Set destination-directory %s: code %d\n", bad[i], st.code);
         abort();
      }
      assert(strlen(bad[i]) < 4 || strstr(st.message.get(), bad[i]) == 0);   // short values match any message

      ApiSettingMutation item[2];
      item[0].name.set("net:max-retries");
      item[0].value.set("7");
      item[1].name.set("xfer:destination-directory");
      item[1].value.set(bad[i]);
      assert(svc.ApplyBatch(item, 2).code == LFTP_API_ERR_INVALID_ARGUMENT);
   }
   ApiSettingEntry e;
   assert(svc.Get("xfer:destination-directory", 0, &e).ok());
   assert(!e.is_overridden);
   assert(svc.Get("net:max-retries", 0, &e).ok());
   assert(strcmp(e.effective_value, "7") != 0);

   // an absolute value outside the root is policy-denied; inside works; empty and unset work
   assert(svc.Set("xfer:destination-directory", 0, "/etc").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.Set("xfer:destination-directory", 0, sub).ok());
   assert(svc.Get("xfer:destination-directory", 0, &e).ok());
   assert(!strcmp(e.effective_value, sub));
   assert(svc.Set("xfer:destination-directory", 0, "").ok());
   assert(svc.Set("xfer:destination-directory", 0, sub).ok());
   ApiSettingMutation ok_item;
   ok_item.name.set("xfer:destination-directory");
   ok_item.value.set(sub);
   assert(svc.ApplyBatch(&ok_item, 1).ok());
   assert(svc.Unset("xfer:destination-directory", 0).ok());

   assert(chdir(saved_cwd) == 0);
   free(saved_cwd);
   assert(rmdir(sub) == 0);
   assert(rmdir(canon) == 0);
   free(canon);
}

static void test_control_characters_are_refused()
{
   using namespace lftp_api;
   char tmpl[] = "/tmp/lftp-api-cc-XXXXXX";
   char *dir = mkdtemp(tmpl);
   assert(dir != 0);
   char *canon = realpath(dir, 0);
   assert(canon != 0);

   ApiPolicy policy;
   assert(policy.ClearAllowedLocalDirs().ok());
   assert(policy.AddAllowedLocalDir(canon).ok());
   policy.Seal();
   SettingsService svc(policy);

   xstring dd;
   dd.setf("%s/x\n!id #", canon);
   ApiSettingEntry e;

   // Set: newline in a path setting, in a free-text setting, and in a closure
   ApiStatus st = svc.Set("xfer:destination-directory", 0, dd);
   assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(strstr(st.message.get(), "!id") == 0);
   assert(svc.Set("ftp:anon-user", 0, "a\nb").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Set("ftp:anon-user", "host.example\n!id", "ok").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Unset("ftp:anon-user", "host.example\n!id").code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Get("xfer:destination-directory", 0, &e).ok());
   assert(!e.is_overridden);
   assert(svc.Get("ftp:anon-user", 0, &e).ok());
   assert(!e.is_overridden);

   // ApplyBatch stays atomic: nothing is applied when a later item has a control character
   ApiSettingMutation batch[3];
   batch[0].name.set("net:max-retries");
   batch[0].value.set("9");
   batch[1].name.set("ftp:anon-user");
   batch[1].value.set("fine");
   batch[2].name.set("ftp:anon-user");
   batch[2].value.set("bad\r!id");
   assert(svc.ApplyBatch(batch, 3).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Get("net:max-retries", 0, &e).ok());
   assert(!e.is_overridden && strcmp(e.effective_value, "9") != 0);
   assert(svc.Get("ftp:anon-user", 0, &e).ok());
   assert(!e.is_overridden);

   // a closure with a newline in a batch is refused too
   ApiSettingMutation cl_item;
   cl_item.name.set("net:max-retries");
   cl_item.closure.set("host\n!id");
   cl_item.value.set("3");
   assert(svc.ApplyBatch(&cl_item, 1).code == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(svc.Get("net:max-retries", 0, &e).ok());
   assert(!e.is_overridden);

   // every default value is free of control characters, so a write-back is accepted
   assert(ResType::types_by_name != 0);
   int checked = 0;
   for(const ResType *t = ResType::types_by_name->each_begin(); t; t = ResType::types_by_name->each_next()) {
      for(const char *p = t->defvalue; p && *p; p++) {
         unsigned char c = static_cast<unsigned char>(*p);
         if(c < 0x20 || c == 0x7f) {
            (void)fprintf(stderr, "default of %s holds control byte 0x%02x\n", t->name, c);
            abort();
         }
      }
      checked++;
   }
   assert(checked > 100);

   // the default cmd:time-style value (it contains "|", not a control character) can be written back
   ResDecl *volatile time_style_decl = &res_time_style;
   assert(time_style_decl != 0);
   assert(svc.Get("cmd:time-style", 0, &e).ok());
   xstring def_style(e.effective_value.get());
   assert(svc.Set("cmd:time-style", 0, def_style).ok());
   assert(svc.Unset("cmd:time-style", 0).ok());
   // UTF-8 values are accepted
   assert(svc.Set("ftp:anon-user", 0, "caf\xc3\xa9> ").ok());
   assert(svc.Unset("ftp:anon-user", 0).ok());

   assert(rmdir(canon) == 0);
   free(canon);
}

int main(int argc, char **argv)
{
   static char fallback_prog[] = "api-settings";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   test_schema_and_crud();
   test_review_focus_security_guards();
   test_atomic_batch_rollback();
   test_unlocked_tier2_policy();
   test_proxy_settings_refuse_bookmark_and_slot_references();
   test_destination_directory_requires_absolute_path();
   test_control_characters_are_refused();
   return 0;
}
