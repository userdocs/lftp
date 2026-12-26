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
   LFTP_API_ERR_NOT_FOUND = 4, /* on FTP and FISH this can also mean that access was denied */
   LFTP_API_ERR_CONFLICT = 5,
   LFTP_API_ERR_PAYLOAD_TOO_LARGE = 6,
   LFTP_API_ERR_RATE_LIMITED = 7,
   LFTP_API_ERR_REMOTE_PROTOCOL = 8,
   LFTP_API_ERR_TIMEOUT = 9,
   LFTP_API_ERR_INTERNAL = 10
} lftp_api_err_t;

/* What it takes to change a setting through this interface.
   Tier 1: a setting on a list of harmless ones.
   Tier 2: a switch set before sealing (lftp_api_policy_allow_login_routing,
   lftp_api_policy_allow_tls_trust_mutation), or, for the settings which hold
   regular expressions, torrent:retracker and api:*, nothing: they are changed
   in lftp's configuration only. Only the lftp program reads lftp.conf and rc:
   a program which links the library must load such a value itself.
   Tier 3: a setting which runs a program (lftp_api_policy_allow_host_exec), and
   every setting which the list does not name, which no switch opens. */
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

/* writable: the policy lets a client change the setting; where requires_closure
   is 1, with a suitable closure only. requires_closure: lftp takes no value
   without a closure, or the setting holds a login (http:authorization,
   http:cookie, ftp:acct) and login routing is not allowed: then set and unset
   need a closure which names one host, without '*', '?', '[' or a backslash
   (http:cookie: "host", "host;path=/dir" or "host;secure"; ftp:acct: also
   "user@host", split at the last '@', the user not empty and without those
   characters), and anything else is LFTP_API_ERR_INVALID_ARGUMENT. The writable
   of a setting entry is about the closure of that entry. */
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
   int active_jobs;               /* jobs of lftp's command line only; the API's
                                     own are in lftp_api_job_list() */
   int debug_level;
   int allowed_local_dir_count;   /* 0: every local path is refused */
} lftp_api_system_info_t;

lftp_api_ctx_t *lftp_api_ctx_create(void);
void lftp_api_ctx_destroy(lftp_api_ctx_t *ctx);
/* Never NULL ("" for a NULL ctx or no error). The pointer stays valid until the
   next call that takes the same ctx; copy the text if it must live longer. */
const char *lftp_api_last_error_message(const lftp_api_ctx_t *ctx);

/* Policy configuration (must be called before lftp_api_ctx_seal) */
lftp_api_err_t lftp_api_policy_allow_tls_trust_mutation(lftp_api_ctx_t *ctx, int allow);
lftp_api_err_t lftp_api_policy_allow_host_exec(lftp_api_ctx_t *ctx, int allow);
/* Default 0. Lets a client change the settings which decide where a login goes
   (proxies, name resolution, the addresses of connections, FTP's TLS switches),
   and set or unset http:authorization, http:cookie and ftp:acct without a
   closure which names one host. It opens no other setting. */
lftp_api_err_t lftp_api_policy_allow_login_routing(lftp_api_ctx_t *ctx, int allow);
/* The local folders. A context has none: every local path (also of a file:
   session) is LFTP_API_ERR_POLICY_DENIED until one is added. Refused with
   LFTP_API_ERR_INVALID_ARGUMENT, whatever else is allowed: "/", a home
   directory and what is above it, a folder which is, holds or lies in
   ~/.ssh, lftp's configuration, data or cache directory, the system
   configuration directory lftp was built with (SYSCONFDIR), /proc, /sys or
   /dev, and a folder which holds a link that one of these leads through.
   Every folder is refused while where one of these leads cannot be followed.
   lftp's directories are those which the environment names when the folder is
   added. The absolute path given, when it has no "..", keeps working
   as a name of the folder although it leads through a link; other links to the
   folder do not. Where the name lies inside another folder, it stands for the
   folder it was added for, and the link cannot be changed, nor can a
   directory above the link be removed, renamed or have its mode changed. */
lftp_api_err_t lftp_api_policy_clear_allowed_local_dirs(lftp_api_ctx_t *ctx);
lftp_api_err_t lftp_api_policy_add_allowed_local_dir(lftp_api_ctx_t *ctx, const char *dir_path);
void lftp_api_ctx_seal(lftp_api_ctx_t *ctx);

/* Advances the context by one round of cooperative SMTask stepping, without
 * blocking. Returns -1 for a NULL ctx, else the number of lftp's internal tasks
 * in the whole process. lftp keeps a task of its own for as long as the process
 * runs, so the number is never 0 and says nothing about pending work: do not
 * use it as a loop condition. Look at the operation, job or schedule instead. */
int lftp_api_ctx_step(lftp_api_ctx_t *ctx);

/* System & diagnostics (ver, capabilities, tasks, debug level) */
lftp_api_err_t lftp_api_system_get_info(lftp_api_ctx_t *ctx, lftp_api_system_info_t *out_info);
/* level: 0 (off) to 10, else LFTP_API_ERR_INVALID_ARGUMENT. It writes
   log:enabled and log:level for the debug log, so it needs what they need:
   without lftp_api_policy_allow_tls_trust_mutation() it is
   LFTP_API_ERR_POLICY_DENIED and nothing changes. */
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

/*
 * Sessions, named slots and the connection cache (scache).
 *
 * Ownership: every struct or array returned through an out parameter belongs
 * to the caller and goes to the matching *_free function; the free functions
 * accept NULL (and a NULL array with any count). Out parameters are mandatory:
 * a NULL one yields LFTP_API_ERR_INVALID_ARGUMENT before anything is changed,
 * and every out parameter is set to 0 on entry, so a failed call never leaves
 * garbage behind. Text fields in returned structs are never NULL (absent text
 * is ""); boolean fields are 0 or 1.
 *
 * Redaction: connect_url, remote_cwd and last_error never contain a password
 * (it is shown as "***"); has_password is 1 when a non-blank password is
 * stored and 0 otherwise, including for a blank ("") password.
 *
 * Operations that change anything (open, login, anon, cd, lcd, close,
 * disconnect_idle, slot assign/set/open/delete, scache adopt/close/clear) seal
 * the policy first, like the settings mutators. Plain reads (get, list) do not.
 *
 * Verification: with verify != 0 a network session returns in state
 * LFTP_API_SESSION_VERIFYING and progresses only through lftp_api_ctx_step();
 * a file: session is checked at once and returns READY. Verification has no
 * deadline of its own: a silent host stays VERIFYING until lftp's own retry
 * limits (net:max-retries, net:timeout) run out, and lftp_api_session_close()
 * cancels it. While a session is VERIFYING it is busy: login, anon, cd, slot
 * assignment, disconnect_idle on that session and the like are refused with
 * LFTP_API_ERR_CONFLICT. lcd does not touch the connection and is accepted, and
 * disconnect_idle with all_sessions skips busy sessions.
 *
 * Slots, the connection cache, bookmarks, aliases and the listing cache are
 * process-global: all contexts and the lftp command line share them. A slot
 * that is edited, replaced or deleted from elsewhere unbinds the API session
 * that was bound to it (the session keeps working; the slot is never
 * re-created behind the editor's back).
 *
 * A NULL password means "not supplied" (a user without a password is
 * refused: ~/.netrc and other sessions' passwords are never consulted);
 * "" is an explicit blank password.
 *
 * Limits: a context holds at most 64 sessions, those in state ERROR included
 * (the copy an operation works on is not one). With 64,
 * lftp_api_session_open(), lftp_api_slot_open_session() and
 * lftp_api_scache_adopt() return LFTP_API_ERR_RATE_LIMITED and change nothing;
 * lftp_api_session_close() makes room. A string given to a session or slot call
 * may have at most 4096 bytes (a slot name at most 64), else
 * LFTP_API_ERR_INVALID_ARGUMENT. A path that becomes longer only by joining it
 * to the session's directory is not refused for that.
 *
 * The user name of an sftp or fish session may hold only ASCII letters and
 * digits, ".", "_", "@", "+", "-" and bytes above 0x7f, and does not start
 * with "-".
 */

/* Protocol allowlist. Startup configuration only: LFTP_API_ERR_POLICY_DENIED
 * once the policy is sealed. An empty allowlist denies every protocol. */
lftp_api_err_t lftp_api_policy_clear_allowed_protocols(lftp_api_ctx_t *ctx);
lftp_api_err_t lftp_api_policy_add_allowed_protocol(lftp_api_ctx_t *ctx, const char *proto);

typedef struct lftp_api_session_open_params {
   const char *url_or_host;
   const char *proto;
   const char *port;
   const char *user;
   const char *password;   /* NULL: not supplied; "": blank password */
   int anonymous;
   int no_bookmark;
   const char *slot_name;  /* bind the new session to this slot (after verification succeeds) */
   int verify;
} lftp_api_session_open_params_t;

typedef struct lftp_api_session_info {
   const char *session_id;
   const char *proto;
   const char *host;
   const char *port;
   const char *user;
   int has_password;
   const char *connect_url;
   const char *remote_cwd;
   const char *local_cwd;
   const char *slot_name;
   int is_connected;
   lftp_api_session_state_t state;
   lftp_api_err_t last_error_code;
   const char *last_error;
} lftp_api_session_info_t;

typedef struct lftp_api_slot_entry {
   const char *name;
   const char *proto;
   const char *host;
   const char *port;
   const char *user;
   int has_password;
   const char *connect_url;
   const char *remote_cwd;
   int is_connected;
} lftp_api_slot_entry_t;

typedef struct lftp_api_scache_entry {
   int pool_index;
   const char *proto;
   const char *host;
   const char *port;
   const char *user;
   int has_password;
   const char *connect_url;
   const char *remote_cwd;
   int is_connected;
} lftp_api_scache_entry_t;

/* WARNING: sftp and fish sessions run ssh with the keys, the agent and the
 * configuration of the user who runs the program. A client that may open such
 * sessions can reach whatever those keys open, without knowing a password. A
 * program whose clients must not do that switches the two protocols off before
 * the policy is sealed: lftp_api_policy_clear_allowed_protocols(), then
 * lftp_api_policy_add_allowed_protocol() for each protocol that it wants.
 *
 * url_or_host may be the name of a bookmark (it is not looked up when proto or
 * no_bookmark is given). A password that the bookmark holds is used with the
 * bookmark's own port only: a port that names another one is
 * LFTP_API_ERR_INVALID_ARGUMENT, unless the call brings its own password. A
 * bookmark without a port stands for the protocol's default (ftp and hftp 21,
 * ftps 990, http 80, https 443). For sftp and fish the configuration of ssh
 * decides that port, so none may be given then. */
lftp_api_err_t lftp_api_session_open(
   lftp_api_ctx_t *ctx, const lftp_api_session_open_params_t *params,
   lftp_api_session_info_t **out_info);
lftp_api_err_t lftp_api_session_get(
   lftp_api_ctx_t *ctx, const char *session_id,
   lftp_api_session_info_t **out_info);
lftp_api_err_t lftp_api_session_list(
   lftp_api_ctx_t *ctx,
   lftp_api_session_info_t **out_items, size_t *out_count);
lftp_api_err_t lftp_api_session_login(
   lftp_api_ctx_t *ctx, const char *session_id,
   const char *user, const char *password, int verify,
   lftp_api_session_info_t **out_info);
lftp_api_err_t lftp_api_session_anon(
   lftp_api_ctx_t *ctx, const char *session_id, int verify,
   lftp_api_session_info_t **out_info);
lftp_api_err_t lftp_api_session_cd(
   lftp_api_ctx_t *ctx, const char *session_id,
   const char *remote_path, int verify,
   lftp_api_session_info_t **out_info);
lftp_api_err_t lftp_api_session_lcd(
   lftp_api_ctx_t *ctx, const char *session_id,
   const char *local_path,
   lftp_api_session_info_t **out_info);
lftp_api_err_t lftp_api_session_disconnect_idle(
   lftp_api_ctx_t *ctx, const char *session_id, int all_sessions);
lftp_api_err_t lftp_api_session_close(
   lftp_api_ctx_t *ctx, const char *session_id, int disconnect);
void lftp_api_session_info_free(lftp_api_session_info_t *info);
void lftp_api_session_info_array_free(lftp_api_session_info_t *items, size_t count);

lftp_api_err_t lftp_api_slot_list(
   lftp_api_ctx_t *ctx,
   lftp_api_slot_entry_t **out_items, size_t *out_count);
lftp_api_err_t lftp_api_slot_get(
   lftp_api_ctx_t *ctx, const char *slot_name,
   lftp_api_slot_entry_t **out_entry);
lftp_api_err_t lftp_api_slot_assign_session(
   lftp_api_ctx_t *ctx, const char *slot_name, const char *session_id,
   lftp_api_slot_entry_t **out_entry);
lftp_api_err_t lftp_api_slot_set_url(
   lftp_api_ctx_t *ctx, const char *slot_name, const char *url,
   lftp_api_slot_entry_t **out_entry);
lftp_api_err_t lftp_api_slot_open_session(
   lftp_api_ctx_t *ctx, const char *slot_name,
   lftp_api_session_info_t **out_info);
lftp_api_err_t lftp_api_slot_delete(lftp_api_ctx_t *ctx, const char *slot_name);
void lftp_api_slot_entry_free(lftp_api_slot_entry_t *entry);
void lftp_api_slot_entry_array_free(lftp_api_slot_entry_t *items, size_t count);

lftp_api_err_t lftp_api_scache_list(
   lftp_api_ctx_t *ctx,
   lftp_api_scache_entry_t **out_items, size_t *out_count);
lftp_api_err_t lftp_api_scache_adopt(
   lftp_api_ctx_t *ctx, int pool_index,
   lftp_api_session_info_t **out_info);
lftp_api_err_t lftp_api_scache_close(lftp_api_ctx_t *ctx, int pool_index);
lftp_api_err_t lftp_api_scache_clear(lftp_api_ctx_t *ctx, int *out_closed_count);
void lftp_api_scache_entry_array_free(lftp_api_scache_entry_t *items, size_t count);

/*
 * Bookmarks, aliases and the directory listing cache.
 *
 * Ownership, NULL out parameters, "" for absent text and 0/1 booleans work as
 * described for sessions above; the matching *_free functions accept NULL.
 * These stores are process-global and shared with the lftp command line and
 * every other context. Changes (bookmark set/delete, alias set/delete, cache
 * flush/configure) seal the policy first; get/list/status do not.
 *
 * Redaction: URL passwords in bookmark urls and alias values are returned as
 * "***". lftp_api_bookmark_set stores no password unless save_password is
 * non-zero or the setting bmk:save-passwords is true. Aliases that would run
 * host commands (and bookmarks that would recurse or inject) are refused. In an
 * alias, after a password only a single word which reads as a site is shown: a
 * dotted host name, "localhost", an IP address, or a URL with such a host (of
 * another word with '@' only what follows it, if that is such a site). Other
 * words there are "***", as are the login of such a URL, its path unless that
 * is in plain characters (a query is not), and the word after an empty password
 * whatever it is.
 *
 * Bookmark file: no bookmark function, and no session open by bookmark name,
 * waits for the lock of another process; they fail with LFTP_API_ERR_CONFLICT.
 * A file which cannot be read or written is LFTP_API_ERR_INTERNAL, or
 * LFTP_API_ERR_POLICY_DENIED where access is refused. All this goes for every
 * lftp_api_session_open whose url_or_host has no scheme, without proto, as a
 * host name may be the name of a bookmark: such a failure is no ruling on the
 * host. Three ways out: a full URL, proto, or no_bookmark.
 *
 * A change which fails leaves the file and the stored bookmarks as they were,
 * with one exception: if the rewrite of the file fails after the file was
 * touched, the file may be damaged and a full copy of the new text is in
 * "bookmarks.new" beside it; the error message says so. The next change renames
 * that copy to "bookmarks.saved" and does not delete it. It is never put over a
 * "bookmarks.saved" which is there: while both exist, every change is refused
 * (LFTP_API_ERR_INTERNAL, the message names both) and nothing is touched until
 * the user has moved away or removed one of the two; reading goes on. A good
 * copy is brought back by moving it over the bookmark file. Anything else than
 * a regular file of the user under "bookmarks.new" refuses changes too: look at
 * it first, it may hold a good copy.
 * "bookmarks.saved" stays until the user removes it and may hold logins which
 * were deleted since.
 *
 * A line of the bookmark file which has a name and no URL is not listed and
 * not counted against the limits; a change writes it back as it is, after the
 * bookmarks. A name which holds a URL with a login (no function here makes one)
 * is listed with the login masked.
 *
 * Limits: 1000 bookmarks and 1000 aliases (those of the command line count),
 * names, urls and values of up to 4096 bytes (LFTP_API_ERR_INVALID_ARGUMENT).
 * A new entry above the number is LFTP_API_ERR_RATE_LIMITED. An entry which
 * exists can be deleted, and overwritten if its name has at most 4096 bytes,
 * also above the number, provided that the set functions accept its name. The
 * command line can make others (a quote in a bookmark name, "&" in an alias
 * name): they count, and only the command line removes them.
 */
typedef struct lftp_api_bookmark_entry {
   const char *name;
   const char *url;     /* password redacted */
} lftp_api_bookmark_entry_t;

typedef struct lftp_api_alias_entry {
   const char *name;
   const char *value;   /* passwords redacted */
} lftp_api_alias_entry_t;

typedef struct lftp_api_cache_status {
   int enabled;
   long bytes_used;
   int entry_count;
   long max_bytes;               /* byte limit (cache:size), always >= 0; there is no unlimited value */
   const char *expire;           /* cache:expire */
   const char *expire_negative;  /* cache:expire-negative */
   int cache_empty_listings;
} lftp_api_cache_status_t;

/* Tri-state and "unchanged" values: enable_tri and cache_empty_tri are
 * -1 (leave unchanged), 0 (off) or 1 (on); max_bytes is -1 (leave unchanged)
 * or >= 0; expire and expire_negative are NULL (leave unchanged) or an lftp
 * time interval. Everything is validated before any of it is applied. */
typedef struct lftp_api_cache_config {
   int enable_tri;
   long max_bytes;
   const char *expire;
   const char *expire_negative;
   int cache_empty_tri;
} lftp_api_cache_config_t;

lftp_api_err_t lftp_api_bookmark_list(
   lftp_api_ctx_t *ctx,
   lftp_api_bookmark_entry_t **out_items, size_t *out_count);
lftp_api_err_t lftp_api_bookmark_get(
   lftp_api_ctx_t *ctx, const char *name,
   lftp_api_bookmark_entry_t **out_entry);
lftp_api_err_t lftp_api_bookmark_set(
   lftp_api_ctx_t *ctx, const char *name, const char *url, int save_password);
lftp_api_err_t lftp_api_bookmark_delete(lftp_api_ctx_t *ctx, const char *name);
void lftp_api_bookmark_entry_free(lftp_api_bookmark_entry_t *entry);
void lftp_api_bookmark_entry_array_free(lftp_api_bookmark_entry_t *items, size_t count);

lftp_api_err_t lftp_api_alias_list(
   lftp_api_ctx_t *ctx,
   lftp_api_alias_entry_t **out_items, size_t *out_count);
lftp_api_err_t lftp_api_alias_get(
   lftp_api_ctx_t *ctx, const char *name,
   lftp_api_alias_entry_t **out_entry);
lftp_api_err_t lftp_api_alias_set(
   lftp_api_ctx_t *ctx, const char *name, const char *value);
lftp_api_err_t lftp_api_alias_delete(lftp_api_ctx_t *ctx, const char *name);
void lftp_api_alias_entry_free(lftp_api_alias_entry_t *entry);
void lftp_api_alias_entry_array_free(lftp_api_alias_entry_t *items, size_t count);

lftp_api_err_t lftp_api_cache_get_status(
   lftp_api_ctx_t *ctx, lftp_api_cache_status_t **out_status);
void lftp_api_cache_status_free(lftp_api_cache_status_t *status);
lftp_api_err_t lftp_api_cache_flush(lftp_api_ctx_t *ctx);
lftp_api_err_t lftp_api_cache_configure(
   lftp_api_ctx_t *ctx, const lftp_api_cache_config_t *config);

/*
 * Filesystem operations.
 *
 * Life cycle: a start call checks its arguments and returns at once with a
 * record of the new operation. The operation advances only inside
 * lftp_api_ctx_step(). Poll it with lftp_api_fs_op_get(), read what it found
 * with lftp_api_fs_op_entries() and lftp_api_fs_op_errors(), and drop it with
 * lftp_api_fs_op_release(). lftp_api_fs_op_list() returns every operation the
 * context holds. lftp_api_fs_op_read() reads the bytes that a cat holds.
 *
 * States: LFTP_API_FS_RUNNING, then exactly one of DONE, FAILED or CANCELLED;
 * an ended operation never changes again. A FAILED one says why in error_code
 * and error_message. lftp_api_fs_op_cancel() takes effect inside the call and
 * leaves the operation CANCELLED with error_code LFTP_API_OK; a request
 * already sent may still be applied by the server, and items_ok counts
 * confirmed work only. An operation that runs longer than its timeout is
 * FAILED with LFTP_API_ERR_TIMEOUT; lftp_api_ctx_step() checks the time.
 * Cancel and timeout keep the entries and item errors received so far.
 * Cancelling an ended operation and releasing a running one are
 * LFTP_API_ERR_CONFLICT, and so are both on the operation of a job (see "Jobs"
 * below).
 *
 * Results: entries may be read while the operation runs: their number grows,
 * and an entry can still be completed until the operation has ended. offset
 * and max_count page through them: max_count 0 means up to 1000, one call
 * returns at most 10000, and an offset past the end gives an empty array. An
 * empty array is LFTP_API_OK with *out_items NULL and *out_count 0. A listing
 * is sorted by name. name is as received; path can be used as an operand and
 * is "" when operable is 0. link_target is the target of a symbolic link, or
 * of a redirect with passwords shown as "***". A read that could not look at
 * some entries still ends DONE, with items_failed and one item error for each.
 *
 * The path of an entry is formed from the operand as it was written. Unless that
 * was absolute or began with "~", it is relative to the directory the session had
 * when the operation started: after lftp_api_session_cd() (or a login) the same
 * text names another file, which matters for rm, mv and the other changes. Make
 * the changes while the session's directory is still the same, or give the read an
 * absolute path, so that the paths it returns are absolute too. "~" and a path
 * that began with "~/" are read from the home directory of the user who is logged
 * in, so after a login as another user they name another file as well.
 *
 * Limits (0 selects the default; a negative value or one above the maximum is
 * LFTP_API_ERR_INVALID_ARGUMENT, but a cat max_bytes above its maximum is
 * LFTP_API_ERR_PAYLOAD_TOO_LARGE). "Changes that scan" are rm with patterns or
 * recursive, mmv and chmod with recursive.
 *
 *   limit                        default   maximum    when reached
 *   max_entries (returned or     10000     1000000    reads: DONE, TRUNC_ENTRIES;
 *     scanned)                                        changes that scan: FAILED,
 *                                                     PAYLOAD_TOO_LARGE, nothing changed
 *   depth_cap (recursion)        64        256        reads: DONE, TRUNC_DEPTH;
 *                                                     changes that scan: as above
 *   max_result_bytes (result     16 MiB    64 MiB     reads: DONE, TRUNC_MEMORY (cat:
 *     memory of one operation)                        see its row); changes that
 *                                                     scan: as above
 *   result memory of one         128 MiB   fixed      as the operation limit; a new
 *     context                                         start: RATE_LIMITED
 *   cat bytes (max_bytes)        1 MiB     16 MiB     FAILED, PAYLOAD_TOO_LARGE; with
 *                                                     allow_truncate: DONE, TRUNC_BYTES.
 *                                                     A cat that a memory limit stops
 *                                                     ends alike, with TRUNC_MEMORY
 *   operands per call            -         1000       INVALID_ARGUMENT
 *   bytes per operand            -         4096       INVALID_ARGUMENT
 *   stored item errors           1000      fixed      counting goes on; only the first
 *                                                     1000 are stored
 *   running / held operations    16 / 64   fixed      RATE_LIMITED
 *     per context
 *   timeout (timeout_ms)         300000    86400000   FAILED, TIMEOUT
 *
 * Ownership: as described for sessions above. Every returned struct or array
 * belongs to the caller and goes to the matching *_free function, which
 * accepts NULL (the bytes of lftp_api_fs_op_read() go to
 * lftp_api_fs_data_free()). It is a copy that stays valid after
 * lftp_api_fs_op_release(), the closing of the session and
 * lftp_api_ctx_destroy(). Text is never NULL.
 * Out parameters are mandatory and set to 0 on entry. Parameter strings are
 * copied during the call. lftp_api_fs_op_free() frees a returned record;
 * lftp_api_fs_op_release() drops the operation and its results in the context.
 *
 * Sealing: a start call seals the policy, also when it is then refused (an
 * unknown session, a bad path). A call refused for a NULL ctx, params,
 * session_id or out parameter does not seal. lftp_api_fs_op_get, _list,
 * _entries, _errors, _read, _cancel and _release never seal, nor does
 * lftp_api_fs_data_free().
 *
 * Sessions: an operation works on its own copy of the session, with the site,
 * login and working directory the session had when it started.
 *   - A session that is VERIFYING starts no operation (CONFLICT).
 *   - lftp_api_session_cd() and changes to slots do not reach operations.
 *   - lftp_api_session_login(), _anon() and _close() (pooled or not) make the
 *     session's running operations CANCELLED and drop the idle connection
 *     kept for its next operation: nothing goes on under the old identity. A
 *     login or anonymous login with verify does this when the call is accepted,
 *     also when the server refuses the login later.
 *   - lftp_api_session_disconnect_idle() drops that idle connection only (of
 *     every session with all_sessions). Running operations continue, and one
 *     that ends later may leave a connection again.
 *   - A refused session call changes none of this. Results stay until they
 *     are released. lftp_api_ctx_destroy() aborts and frees every operation
 *     before the sessions.
 *
 * Confinement on file: sessions. The path is resolved once, at the start,
 * against the allowed local directories (symbolic links inside them may be
 * followed here; for a change, and for a list with itself, the last component
 * is kept as typed). Every later access walks down from an allowed directory
 * one component at a time:
 *   - no system call after the check follows a symbolic link below the allowed
 *     directory; a component that was swapped for one is
 *     LFTP_API_ERR_POLICY_DENIED, even if the link points inside;
 *   - a recursive walk never enters a symbolic link;
 *   - cat reads regular files only;
 *   - rm, rmdir, mv, ln and chmod never touch an allowed directory itself.
 * Not guaranteed:
 *   - if another process moves a directory that is already open out of the
 *     allowed directory, the one call using it acts on the moved directory
 *     (the next access walks again and fails);
 *   - hard links and mount points inside an allowed directory count as inside;
 *   - the allowed directories and those above them are trusted after startup;
 *   - that the target of mv and ln does not exist is checked before the call,
 *     not atomically with it;
 *   - a remote server is sent path text, so a race on the server is out of
 *     reach.
 */
typedef enum lftp_api_fs_op_kind {
   LFTP_API_FS_LIST = 0, LFTP_API_FS_FIND = 1, LFTP_API_FS_DU = 2, LFTP_API_FS_GLOB = 3, LFTP_API_FS_CAT = 4,
   LFTP_API_FS_MKDIR = 5, LFTP_API_FS_RM = 6, LFTP_API_FS_RMDIR = 7, LFTP_API_FS_MV = 8, LFTP_API_FS_MMV = 9,
   LFTP_API_FS_LN = 10, LFTP_API_FS_CHMOD = 11
} lftp_api_fs_op_kind_t;

typedef enum lftp_api_fs_op_state {
   LFTP_API_FS_RUNNING = 0, LFTP_API_FS_DONE = 1, LFTP_API_FS_FAILED = 2, LFTP_API_FS_CANCELLED = 3
} lftp_api_fs_op_state_t;

typedef enum lftp_api_fs_type {
   LFTP_API_FS_TYPE_UNKNOWN = 0, LFTP_API_FS_TYPE_FILE = 1, LFTP_API_FS_TYPE_DIRECTORY = 2,
   LFTP_API_FS_TYPE_SYMLINK = 3, LFTP_API_FS_TYPE_REDIRECT = 4, LFTP_API_FS_TYPE_OTHER = 5
} lftp_api_fs_type_t;
/* OTHER is a FIFO, a socket, a device or a door (file:, ftp, ftps, fish and sftp
   sessions; an HTTP index does not tell). On a remote session it has no size, and
   du counts none for it. In a change it is a leaf, as a file is, and it is never
   the target that overwrite replaces. */

#define LFTP_API_FS_TRUNC_ENTRIES 1
#define LFTP_API_FS_TRUNC_DEPTH   2
#define LFTP_API_FS_TRUNC_MEMORY  4
#define LFTP_API_FS_TRUNC_BYTES   8

typedef struct lftp_api_fs_limits {   /* 0 in any field: the default */
   long max_entries;       /* a list that has more stops reading and keeps the first ones it read,
                              in directory order, sorted by name: not the first by name of all */
   long depth_cap;
   long long max_result_bytes;
   long timeout_ms;
} lftp_api_fs_limits_t;

typedef struct lftp_api_fs_list_params {
   const char *path;        /* NULL or "": the session's directory */
   int itself;              /* describe the path itself, like "cls -d" */
   int refresh;             /* ignore cached listings: "recls", "rels" */
   int exact;               /* 1: also request missing sizes and exact times, one request per file */
   lftp_api_fs_limits_t limits;
} lftp_api_fs_list_params_t;

typedef struct lftp_api_fs_find_params {
   const char *path;        /* NULL or "": the session's directory */
   int limit_depth;         /* 1: use max_depth; 0: down to limits.depth_cap */
   long max_depth;          /* 0: only the path itself */
   int refresh;
   lftp_api_fs_limits_t limits;
} lftp_api_fs_find_params_t;

typedef struct lftp_api_fs_du_params {
   const char *path;        /* NULL or "": the session's directory */
   int limit_depth;
   long max_depth;          /* deepest directory reported; all levels are counted */
   int all_files;           /* report files too */
   int separate_dirs;       /* do not add subdirectories to their parent */
   long long block_size;    /* round each file up to this size; 0: exact bytes */
   const char *const *exclude_globs;   /* matched against the name */
   size_t exclude_count;
   int refresh;
   /* When the walk is cut (a truncated flag is set) or has item errors, the totals are
      lower bounds: what was not read is not counted. A cut listing holds the first
      entries in directory order. */
   lftp_api_fs_limits_t limits;
} lftp_api_fs_du_params_t;

typedef enum lftp_api_fs_glob_type {
   LFTP_API_FS_GLOB_ANY = 0, LFTP_API_FS_GLOB_FILES = 1, LFTP_API_FS_GLOB_DIRS = 2
} lftp_api_fs_glob_type_t;

typedef struct lftp_api_fs_glob_params {
   const char *pattern;
   lftp_api_fs_glob_type_t type;
   int refresh;
   lftp_api_fs_limits_t limits;
} lftp_api_fs_glob_params_t;

/* cat: the bytes of one regular file, held in memory by the operation and read
   with offset and length while it runs or after it is DONE. A file longer than
   max_bytes is PAYLOAD_TOO_LARGE and none of its bytes can be read; with
   allow_truncate the first max_bytes bytes are kept and TRUNC_BYTES is set. A
   cat that the result memory of the operation (16 MiB) or of the context stops
   ends the same way: PAYLOAD_TOO_LARGE, or with allow_truncate DONE with
   TRUNC_MEMORY. A FAILED operation holds no data, except one that timed out.
   That one and a CANCELLED one keep the bytes read so far, which stay counted
   until lftp_api_fs_op_release(). Only the file itself is read: a symbolic link
   is followed on file: sessions only inside the allowed directories, and a
   remote redirect is never followed (REMOTE_PROTOCOL). */
typedef struct lftp_api_fs_cat_params {
   const char *path;
   long long offset;        /* first byte, >= 0; past the end: DONE with no bytes */
   long long max_bytes;     /* 0: 1 MiB; at most 16 MiB */
   int allow_truncate;      /* 0: a longer file fails with PAYLOAD_TOO_LARGE */
   long timeout_ms;         /* 0: 300000 */
} lftp_api_fs_cat_params_t;

/* Mutations. Each acts on the named entries themselves (a symbolic link is
   removed, renamed or linked, never followed) and ends with the first failed
   item's error code, items_ok, items_failed and one item error per failure.
   A target that is the working directory, the home directory, an ancestor of
   either, the root, "~user", an allowed directory or an ancestor of one is
   refused (INVALID_ARGUMENT), and so is a ".." component. On FTP a path that
   a server may read as another one (a VMS directory specification) is CONFLICT.
   In a session opened as "http://host/dir", without the final slash, relative
   paths are read next to "dir", and both directories, "dir" and the one that
   holds it, are protected. Once a verified open has found "dir" to be a directory
   (a PROPFIND answer, http:use-propfind), they are read inside it. After
   lftp_api_session_cd() they are read inside the directory that the call named; a
   relative one is itself read next to "dir". Over HTTP and HFTP no operation,
   reads included, can address an entry named "~" at the root or anything below
   it (INVALID_ARGUMENT); in a session whose directory is there, every relative
   operand is refused until lftp_api_session_cd() leads elsewhere.

   rm with patterns or recursive, mmv and chmod with recursive first look up
   every path, expand every pattern and walk every tree; only then are the
   changes made, what a directory holds before the directory. The operation ends
   with nothing changed when a path, or a directory that a pattern matched and
   that has to be walked, cannot be looked up or listed (a remote path must be
   shown by the listing of its parent: else REMOTE_PROTOCOL, "its type is not
   known"), when a pattern matches nothing (NOT_FOUND, or the error of a
   directory on its way that could not be read), when max_entries, depth_cap or
   max_result_bytes is reached (PAYLOAD_TOO_LARGE; the limits hold for all paths
   together), or when a path or a match is one of the targets refused above.

   Inside a tree a failed entry does not stop the others, but every directory
   above it, up to the path that was given, is left as it is (CONFLICT, "not
   attempted"). Failed entries are: a directory that cannot be listed, a name
   that cannot be sent, a redirect (INVALID_ARGUMENT: never removed, never moved
   by mmv and never changed; mv and ln do not ask the server about their source),
   an entry of unknown type (REMOTE_PROTOCOL, or the reason why it
   could not be read), and a change that the server or system refuses. An entry
   that is reached twice is handled once. On HTTP, where a DELETE of a directory
   takes everything in it, a directory is removed only when a PROPFIND has just
   shown it to be empty: what the server's index does not show stays, and so
   does the directory (REMOTE_PROTOCOL), as does every directory on a server
   that does not answer PROPFIND. An entry that the index shows as a file is
   asked about before it is removed or moved by mmv; before the DELETE itself the
   server is asked once more with a PROPFIND, as for the rm command (lftp(1)),
   and a file is kept if it does not tell (REMOTE_PROTOCOL).
   rm of a file and mmv first ask an HTTP server about "name/" for what they
   remove or move; mv and mmv ask about "to/" for the target, with overwrite
   always, without it when the index lacks the name. A server that answers that
   for a file, or for a name that is not there, with 400, 405 or 501 gets the
   change refused. With 200 the name counts as a collection: rm of it, and mv or
   mmv onto it, are refused, and an mmv source is moved as one.

   Over FISH the server is asked about every directory that such a change walks
   before it is entered (not those written above the path that was given, or
   before the first wildcard of a pattern), and before every chmod: a symbolic
   link is not gone into and its mode is not changed. Every mv, mmv and ln asks
   about its target in the same command: one that exists by then in any form, or
   with overwrite one that is not a plain file, is CONFLICT. Over FTP the types come
   from the server's listing, so a server that sends newlines in names raw can be
   misled by whoever can create files there; entries that its listing is
   ambiguous about count as of unknown type and are refused.

   In a pattern a backslash makes the next character a plain one: a leading "\~"
   is a name in the current directory, not the home, and it is read as "./~". In
   rm and mmv a "/" at the end of a pattern that has a wildcard matches directories
   only, and never a symbolic link, also not one to a directory (glob returns
   those). Without a wildcard that "/" is ignored: "link/" is the link itself. */
typedef struct lftp_api_fs_paths_params {      /* mkdir, rmdir */
   const char *const *paths;
   size_t path_count;
   int parents;             /* mkdir only: create missing parents; an existing directory is not an error */
   lftp_api_fs_limits_t limits;
} lftp_api_fs_paths_params_t;

typedef struct lftp_api_fs_rm_params {
   const char *const *paths;
   size_t path_count;
   int patterns;            /* 1: expand wildcards ("mrm"); a directory that
                               matches is removed only with recursive */
   int recursive;           /* 1: remove directories with their contents; a
                               link to a directory is removed, not followed */
   lftp_api_fs_limits_t limits;
} lftp_api_fs_rm_params_t;

/* mmv: moves every match of the patterns into dest_dir, which must be a
   directory; directories are moved as a whole. A match whose name is in dest_dir
   already (unless overwrite replaces it), or was taken by an earlier match, is
   CONFLICT, and so is a match that is in dest_dir already. A match that is
   dest_dir or a directory above it is INVALID_ARGUMENT. */
typedef struct lftp_api_fs_mmv_params {
   const char *const *patterns;
   size_t pattern_count;
   const char *dest_dir;    /* a remote path starting with '~' is refused */
   int overwrite;           /* 1: replace an existing file, never a directory,
                               and never a name another match was moved to */
   lftp_api_fs_limits_t limits;
} lftp_api_fs_mmv_params_t;

typedef struct lftp_api_fs_mv_params {
   const char *from;
   const char *to;          /* a trailing "/" appends the name of "from" */
   int overwrite;           /* 1: replace an existing file, never a directory */
   long timeout_ms;
} lftp_api_fs_mv_params_t;

typedef struct lftp_api_fs_ln_params {
   const char *target;
   const char *link_path;
   int symbolic;
   long timeout_ms;
} lftp_api_fs_ln_params_t;

typedef struct lftp_api_fs_chmod_params {
   const char *const *paths;
   size_t path_count;
   const char *mode;        /* "644", "u+x,go-w"; at most 4096 bytes */
   int recursive;           /* 1: the contents too; links below a path are skipped */
   lftp_api_fs_limits_t limits;
} lftp_api_fs_chmod_params_t;

/* ---- Actions --------------------------------------------------------------
 *
 * An action is one call that runs later: from a queue, from a schedule or
 * directly as a job. It is checked when it is accepted, as far as that needs no
 * connection, with the refusals of the call itself, and everything it points to
 * is copied then. A file system action also remembers the directory that its
 * session has at that moment and acts there, whatever "cd" comes later.
 *
 * Zero the whole struct before filling it in. Later versions add kinds, so its
 * size can grow, and fields that are not set must be 0. */
typedef enum lftp_api_action_kind {   /* 0 is no kind: a zeroed struct is refused */
   LFTP_API_ACTION_FS_MKDIR = 1, LFTP_API_ACTION_FS_RMDIR = 2, LFTP_API_ACTION_FS_RM = 3,
   LFTP_API_ACTION_FS_MV = 4, LFTP_API_ACTION_FS_MMV = 5, LFTP_API_ACTION_FS_LN = 6,
   LFTP_API_ACTION_FS_CHMOD = 7, LFTP_API_ACTION_SLEEP = 8
} lftp_api_action_kind_t;

typedef struct lftp_api_sleep_params {
   long long duration_ms;   /* 0 to 365 days */
} lftp_api_sleep_params_t;

typedef struct lftp_api_action {
   lftp_api_action_kind_t kind;
   const char *session_id;  /* required for LFTP_API_ACTION_FS_*; NULL or "" for SLEEP */
   union {                  /* the member that "kind" names */
      lftp_api_fs_paths_params_t paths;   /* FS_MKDIR and FS_RMDIR */
      lftp_api_fs_rm_params_t rm;
      lftp_api_fs_mv_params_t mv;
      lftp_api_fs_mmv_params_t mmv;
      lftp_api_fs_ln_params_t ln;
      lftp_api_fs_chmod_params_t chmod;
      lftp_api_sleep_params_t sleep;
   } params;
} lftp_api_action_t;

/* The state of a job, which is an action that was accepted. DONE, FAILED and
   CANCELLED are final. */
typedef enum lftp_api_job_state {
   LFTP_API_JOB_WAITING = 0, LFTP_API_JOB_RUNNING = 1, LFTP_API_JOB_SUSPENDED = 2,
   LFTP_API_JOB_DONE = 3, LFTP_API_JOB_FAILED = 4, LFTP_API_JOB_CANCELLED = 5
} lftp_api_job_state_t;

/* A record of one operation, as it was when it was read. */
typedef struct lftp_api_fs_op {
   const char *op_id;
   const char *session_id;
   lftp_api_fs_op_kind_t kind;
   lftp_api_fs_op_state_t state;
   lftp_api_err_t error_code;     /* LFTP_API_OK unless FAILED */
   const char *error_message;     /* redacted; "" unless FAILED */
   long entry_count;
   long long byte_count;          /* cat: bytes held; du: total size */
   long items_ok;
   long items_failed;
   int truncated;                 /* LFTP_API_FS_TRUNC_* bits */
} lftp_api_fs_op_t;

typedef struct lftp_api_fs_entry {
   const char *name;              /* as received */
   const char *path;              /* usable as an operand while the session's directory is
                                     the one it had at the start (see above); "" when
                                     operable is 0 */
   int operable;
   lftp_api_fs_type_t type;
   int depth;                     /* 0: the start path or a direct child of a listed directory */
   int has_size;
   long long size;
   int has_mtime;
   long long mtime;               /* seconds since the Epoch */
   int mtime_precision;           /* seconds of uncertainty; 0: exact */
   int has_mode;
   unsigned mode;                 /* permission bits, 07777 */
   const char *user;              /* "" when unknown */
   const char *group;             /* "" when unknown */
   int nlinks;                    /* 0 when unknown */
   const char *link_target;       /* "" unless a symbolic link or a redirect */
   long long du_files;            /* du: files counted below the entry */
} lftp_api_fs_entry_t;

typedef struct lftp_api_fs_item_error {
   const char *path;              /* as given; masked for the operation of a job */
   lftp_api_err_t code;
   const char *message;           /* redacted */
   int sys_errno;                 /* 0 when no system call failed */
} lftp_api_fs_item_error_t;

/* Lists a directory, or describes one path with params->itself. */
lftp_api_err_t lftp_api_fs_list(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_list_params_t *params, lftp_api_fs_op_t **out_op);
/* find: the path itself, then its tree in order of name, depth first. A link is
 * an entry and is never entered. */
lftp_api_err_t lftp_api_fs_find(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_find_params_t *params, lftp_api_fs_op_t **out_op);
/* du: one entry per directory (and per file with all_files), a directory after
 * what it holds, with the sum of the file sizes (size) and the number of files
 * (du_files) below it; byte_count is the total. */
lftp_api_err_t lftp_api_fs_du(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_du_params_t *params, lftp_api_fs_op_t **out_op);
/* glob: the entries whose path matches params->pattern, component by component.
 * A "/" at the end of the pattern selects LFTP_API_FS_GLOB_DIRS when type is ANY;
 * a type that was given wins over it. A type leaves out only what is known to be
 * of the other kind: symbolic links, also links to files, OTHER and entries of
 * unknown type are returned with FILES and with DIRS, so look at the type of an entry
 * before changing it. A type that is not one of lftp_api_fs_glob_type_t is
 * LFTP_API_ERR_INVALID_ARGUMENT. */
lftp_api_err_t lftp_api_fs_glob(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_glob_params_t *params, lftp_api_fs_op_t **out_op);
/* cat: reads one regular file into the operation. */
lftp_api_err_t lftp_api_fs_cat(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_cat_params_t *params, lftp_api_fs_op_t **out_op);
/* Copies bytes that a cat holds, from offset, at most max_bytes of them (0: all),
 * also while it is RUNNING. On success *out_data is never NULL; it holds
 * *out_size bytes, which may include NULs, and one NUL after them, and belongs to
 * the caller (lftp_api_fs_data_free). An offset past what is held gives 0 bytes.
 * Both outputs are 0 after a refusal: a negative offset or max_bytes, or an
 * operation that is not a cat (INVALID_ARGUMENT), or an unknown id (NOT_FOUND). */
lftp_api_err_t lftp_api_fs_op_read(
   lftp_api_ctx_t *ctx, const char *op_id, long long offset, long long max_bytes,
   void **out_data, size_t *out_size);
/* The changes: see "Mutations" above. rmdir, ln and chmod are refused at the
 * start on HTTP (REMOTE_PROTOCOL); rm with recursive removes directories there
 * that are empty. */
lftp_api_err_t lftp_api_fs_mkdir(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_paths_params_t *params, lftp_api_fs_op_t **out_op);
lftp_api_err_t lftp_api_fs_rmdir(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_paths_params_t *params, lftp_api_fs_op_t **out_op);
/* A directory is removed only with recursive. */
lftp_api_err_t lftp_api_fs_rm(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_rm_params_t *params, lftp_api_fs_op_t **out_op);
/* An existing target is CONFLICT; with overwrite a file, and nothing else, is
 * replaced. Over HTTP and HFTP the MOVE of mv and mmv without overwrite carries
 * "Overwrite: F", so that a server which honours it (RFC 4918) keeps a target
 * that the lookups did not see (hidden by the index and not described); its 412
 * answer is CONFLICT. A MOVE whose answer is lost is sent again: such a CONFLICT
 * can then mean that the first one was done (the source is gone), as NOT_FOUND
 * for the source can. */
lftp_api_err_t lftp_api_fs_mv(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_mv_params_t *params, lftp_api_fs_op_t **out_op);
lftp_api_err_t lftp_api_fs_mmv(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_mmv_params_t *params, lftp_api_fs_op_t **out_op);
/* A symbolic link's target is text; on a file: session it must be relative
 * without ".." or an absolute path inside the allowed directories. */
lftp_api_err_t lftp_api_fs_ln(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_ln_params_t *params, lftp_api_fs_op_t **out_op);
/* On a file: session the setuid and setgid bits are never added (POLICY_DENIED). */
lftp_api_err_t lftp_api_fs_chmod(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_chmod_params_t *params, lftp_api_fs_op_t **out_op);
lftp_api_err_t lftp_api_fs_op_get(
   lftp_api_ctx_t *ctx, const char *op_id, lftp_api_fs_op_t **out_op);
lftp_api_err_t lftp_api_fs_op_list(
   lftp_api_ctx_t *ctx, lftp_api_fs_op_t **out_items, size_t *out_count);
lftp_api_err_t lftp_api_fs_op_entries(
   lftp_api_ctx_t *ctx, const char *op_id, long offset, long max_count,
   lftp_api_fs_entry_t **out_items, size_t *out_count);
lftp_api_err_t lftp_api_fs_op_errors(
   lftp_api_ctx_t *ctx, const char *op_id,
   lftp_api_fs_item_error_t **out_items, size_t *out_count);
lftp_api_err_t lftp_api_fs_op_cancel(lftp_api_ctx_t *ctx, const char *op_id);
lftp_api_err_t lftp_api_fs_op_release(lftp_api_ctx_t *ctx, const char *op_id);

void lftp_api_fs_op_free(lftp_api_fs_op_t *op);
void lftp_api_fs_op_array_free(lftp_api_fs_op_t *items, size_t count);
void lftp_api_fs_entry_array_free(lftp_api_fs_entry_t *items, size_t count);
void lftp_api_fs_item_error_array_free(lftp_api_fs_item_error_t *items, size_t count);
void lftp_api_fs_data_free(void *data);

/*
 * Jobs.
 *
 * A job is an action (see "Actions" above) that was accepted, with its record.
 * lftp_api_job_start() accepts one to run now: it checks it and starts it at
 * once where it can. lftp_api_queue_add() accepts one to run when its turn
 * comes (see "Queues" below), and lftp_api_schedule_create() one from which a
 * job is made for each run (see "Schedules" below). Such an item of a queue or
 * run of a schedule is a job too, with the same record and the same job calls.
 * A job advances only inside lftp_api_ctx_step(). Poll it with
 * lftp_api_job_get() or follow its events (see "Events" below), read what
 * failed with lftp_api_job_errors() and drop its record with
 * lftp_api_job_release(). The ids are "job-<n>", never used again in a context.
 * What is said below of starting is about directly started jobs: an item of a
 * queue, a sleep too, is WAITING until its queue starts it; a run of a schedule
 * is made when it is due, with the schedule's id in schedule_id, and then
 * starts like a directly started job.
 *
 * States: LFTP_API_JOB_WAITING, LFTP_API_JOB_RUNNING and
 * LFTP_API_JOB_SUSPENDED, then exactly one of DONE, FAILED or CANCELLED; an
 * ended job never changes again. A job is WAITING while there is no room for its
 * operation, while its session is being verified and, as returned by the start
 * call, while an older file system job waits; a directly started sleep never
 * waits. The start call does not start a file system job past an older one that
 * waits, but a later step can: a job whose session is VERIFYING does not hold up
 * the younger ones of other sessions. The start call may return a job that is
 * WAITING, RUNNING or has ended already. A FAILED job says why in error_code and
 * error_message.
 *
 * Numbers and times: -1 means unknown or not yet, never 0. created_ms, start_ms
 * and end_ms are milliseconds since the Epoch. items_ok and items_failed count
 * confirmed work of a file system job from its start on (-1 for a sleep).
 * bytes_done, bytes_total, rate_bps and eta_sec are -1 for every action of this
 * version.
 *
 * Session and directory: a file system job works with the site and login of its
 * session and acts in the directory that the session had when the action was
 * accepted (for a run: when its schedule was created). A later
 * lftp_api_session_cd() does not move it; the directory that the session has
 * when the job starts is protected as well. A session that is VERIFYING accepts
 * no action (CONFLICT), and a waiting job waits until the verification has
 * ended. lftp_api_session_login(), _anon() and _close() make
 * the session's jobs that have not ended CANCELLED, waiting and suspended ones
 * too, at the same point at which they cancel its operations (see "Sessions"
 * above), and end its schedules. A sleep belongs to no session.
 *
 * Operations: op_id names the operation of a file system job while the job is
 * RUNNING or SUSPENDED. lftp_api_fs_op_get(), _list(), _entries() and _errors()
 * read it; lftp_api_fs_op_cancel() and _release() on it are CONFLICT, as the
 * job ends and drops it. Once the job has ended, op_id names nothing
 * (NOT_FOUND); the item errors stay with the job (lftp_api_job_errors()).
 * lftp_api_job_errors() and lftp_api_fs_op_errors() show the paths of a job's
 * operation with the session's password masked; the latter gives those of other
 * operations as they are. The action's timeout_ms (in limits, or of its own for
 * mv and ln) runs from the start of the job, not while it waits.
 *
 * Kill: lftp_api_job_kill() takes effect inside the call and leaves the job
 * CANCELLED with error_code LFTP_API_OK. A request already sent may still be
 * applied by the server.
 *
 * Suspend (RUNNING jobs only; to hold back a waiting item, freeze its queue or
 * remove it) takes effect between requests: nothing new is sent, but a request
 * on its way goes on, and what the server confirms is counted. The time limit
 * runs while such a request is unanswered and stands otherwise, so a suspended
 * job can still end (FAILED, TIMEOUT). Its connection is not kept open: the
 * server, or net:idle (3 minutes by default), may close it, and the next
 * request after a resume connects again. A suspended job whose connection
 * another session of the same site has taken may wait up to
 * net:reconnect-interval-base (15 s by default; longer after further failed
 * attempts) after a resume, and that wait counts against timeout_ms. The
 * operation of a suspended job is not among the 16 running ones but still among
 * the 64 held; lftp_api_job_resume() is RATE_LIMITED, and the job stays
 * SUSPENDED, while 16 others run. A suspended sleep keeps the time that it has
 * left.
 *
 * Refusals: NOT_FOUND for an unknown job or session id. CONFLICT for kill,
 * suspend or resume of a job that has ended (also in a way that no step has seen
 * yet: the call then records the end), for suspend of a job that is not RUNNING,
 * resume of one that is not SUSPENDED and release of one that has not ended.
 * RATE_LIMITED from a start when too many jobs have not ended (waiting items of
 * queues are not counted, runs of schedules are), and from a resume as above. A
 * start that finds no room for the operation is not refused: the job is WAITING.
 *
 * Records: an ended job stays until lftp_api_job_release(). When there are more
 * than 1000 ended jobs, or they and their item errors take more than 16 MiB,
 * records are dropped until they fit: first those of jobs that were CANCELLED
 * before they started, then those of the other runs of schedules, then the rest;
 * in each of these three groups the one that ended first goes first. The one
 * that ended last in each group is not dropped for room, so that a job that was
 * just cancelled, the run that ended last (of all schedules) and the result that
 * came last can be read; these three can together pass the 16 MiB. A record
 * that is too large by itself is kept without its item errors (the counts stay).
 * A job that has not ended is never dropped. Of the finished runs of one
 * schedule only the newest 10 stay.
 *
 * Limits (per context):
 *
 *   limit                                   value       when reached
 *   jobs that have not ended, not counting  256         start: RATE_LIMITED,
 *     waiting items of queues                             queues and schedules
 *                                                         wait
 *   parameters of jobs and schedules that   16 MiB      start: PAYLOAD_TOO_LARGE
 *     have not ended
 *   running / held operations, shared with  16 / 64     the job is WAITING (also
 *     lftp_api_fs_*: unreleased ones count              resume: see above)
 *   result memory of the context            128 MiB     the job is WAITING
 *   ended job records                       1000        some go, see above
 *   memory of ended records                 16 MiB      some go, see above
 *   stored item errors of one job           1000        counting goes on
 *   label                                   256 bytes   cut, ends in "..." or, with
 *                                                       operands not named in it,
 *                                                       in "... (+N more)"
 *   sleep duration_ms                       0 to 365    INVALID_ARGUMENT
 *                                           days
 *   jobs of one lftp_api_job_list() call    10000       a larger max_count counts
 *                                                       as 10000; 0: up to 1000
 *
 * Operands and the fields of limits are bounded as for the filesystem
 * operations.
 *
 * Sealing: lftp_api_job_start(), _kill(), _suspend() and _resume() seal the
 * policy, also when they are then refused. A call refused for a NULL ctx,
 * action, job_id or out parameter does not seal. lftp_api_job_get(), _list(),
 * _errors(), _release() and the free functions never seal. The policy is checked
 * when an action is accepted and again when the job starts.
 *
 * Ownership: as for the filesystem operations. The action and everything it
 * points to are copied during the call. A returned record is a copy that stays
 * valid after lftp_api_job_release() and lftp_api_ctx_destroy(); free it with
 * lftp_api_job_free() or lftp_api_job_array_free(), and item errors with
 * lftp_api_fs_item_error_array_free(). Text is never NULL. Out parameters are
 * mandatory and set to 0 on entry. An empty list is LFTP_API_OK with
 * *out_items NULL and *out_count 0. lftp_api_ctx_destroy() aborts every job
 * and drops every schedule.
 *
 * Jobs of the command line (core is 1): in a process that also runs lftp's
 * command line, its jobs are listed after the API's own, read only: kill,
 * suspend, resume and release of one are POLICY_DENIED. Their id is "core-<n>"
 * and can come back for another job; a job without a number has an empty id, and
 * a parent without one gives an empty parent_id. Known are only the type (which
 * is also the label), these ids, the state and, for a job that moves data,
 * bytes_done and rate_bps; kind is 0, the command line is not shown and there
 * are no item errors. A FAILED one has error_code LFTP_API_ERR_INTERNAL and its
 * exit code in error_message. They are in the core's own order, which can change
 * between two calls: read them all in one call for a consistent view. A failed
 * torrent, and a shell command ended by a signal, have exit code 0 and are
 * listed as DONE. A finished "cmd" or "queue" shows as RUNNING until core
 * removes it; then its id is NOT_FOUND.
 *
 * Waiting for a job: no call blocks. Step the context and look at the job:
 *
 *   lftp_api_job_t *job = NULL;
 *   lftp_api_err_t err = lftp_api_job_start(ctx, &action, &job);
 *   while(err == LFTP_API_OK && job->state < LFTP_API_JOB_DONE) {
 *      lftp_api_job_t *next = NULL;
 *      lftp_api_ctx_step(ctx);
 *      poll(NULL, 0, 10);
 *      err = lftp_api_job_get(ctx, job->job_id, &next);
 *      lftp_api_job_free(job);
 *      job = next;
 *   }
 *   lftp_api_job_free(job);
 *
 * A caller that sleeps in a poll() of its own is not woken by lftp: it steps on
 * a timer while anything is unfinished, as above. lftp_api_ctx_step() plans a
 * wake-up only for a C++ caller that sleeps in lftp's SMTask::Block(). Such a
 * caller steps once more, before it sleeps, after any call that starts, resumes
 * or changes something (the creation of a schedule too); with several contexts
 * in one process only the wake-up planned by the one stepped last is kept.
 */
typedef struct lftp_api_job {
   const char *job_id;
   const char *parent_id;         /* of a command line job; else "" */
   const char *type;              /* "fs.mkdir" ... "fs.chmod", "sleep"; of a command
                                     line job, its kind ("get", "mirror", ...) */
   const char *label;             /* for people, never parsed; passwords masked */
   const char *session_id;        /* "" for a sleep and a command line job */
   const char *queue_id;          /* "" unless it came from a queue */
   const char *schedule_id;       /* "" unless it came from a schedule */
   const char *op_id;             /* of a file system job, from its start on; else "" */
   lftp_api_action_kind_t kind;   /* 0 for a command line job */
   lftp_api_job_state_t state;
   lftp_api_err_t error_code;     /* LFTP_API_OK unless FAILED */
   const char *error_message;     /* redacted; "" unless FAILED */
   long long created_ms;
   long long start_ms;
   long long end_ms;
   long long items_ok;
   long long items_failed;
   long long bytes_done;
   long long bytes_total;
   long long rate_bps;            /* bytes per second */
   long long eta_sec;
   int core;                      /* 1: a job of the command line, read only */
} lftp_api_job_t;

/* Accepts the action as a job; see "Actions" and "Jobs" above. */
lftp_api_err_t lftp_api_job_start(
   lftp_api_ctx_t *ctx, const lftp_api_action_t *action, lftp_api_job_t **out_job);
lftp_api_err_t lftp_api_job_get(
   lftp_api_ctx_t *ctx, const char *job_id, lftp_api_job_t **out_job);
/* The API's jobs in order of creation, then those of the command line. offset
 * and max_count page through them: max_count 0 means up to 1000, one call
 * returns at most 10000 (a larger max_count is not refused), and an offset past
 * the end gives an empty array. A negative offset or max_count is
 * INVALID_ARGUMENT. */
lftp_api_err_t lftp_api_job_list(
   lftp_api_ctx_t *ctx, long offset, long max_count,
   lftp_api_job_t **out_items, size_t *out_count);
/* The item errors so far, also of a job that has not ended. */
lftp_api_err_t lftp_api_job_errors(
   lftp_api_ctx_t *ctx, const char *job_id,
   lftp_api_fs_item_error_t **out_items, size_t *out_count);
lftp_api_err_t lftp_api_job_kill(lftp_api_ctx_t *ctx, const char *job_id);
lftp_api_err_t lftp_api_job_suspend(lftp_api_ctx_t *ctx, const char *job_id);
lftp_api_err_t lftp_api_job_resume(lftp_api_ctx_t *ctx, const char *job_id);
/* Drops the record of an ended job. */
lftp_api_err_t lftp_api_job_release(lftp_api_ctx_t *ctx, const char *job_id);

void lftp_api_job_free(lftp_api_job_t *job);
void lftp_api_job_array_free(lftp_api_job_t *items, size_t count);

/*
 * Queues.
 *
 * A queue holds jobs that start later, in order. lftp_api_queue_add() takes an
 * action, checks it as lftp_api_job_start() does and returns its job: WAITING,
 * with the queue's id in queue_id. That job is the item, and it stays the same
 * job after it has left the queue (see "Jobs" above): get, errors, kill,
 * suspend, resume and release work on it by job_id, and lftp_api_job_list()
 * shows it, in the order of creation and not that of the queue. These queues
 * belong to the context; they are not the "queue" of lftp's command line.
 * Their ids are "queue-<n>", never used again in a context.
 *
 * Starting: only lftp_api_ctx_step() starts items. A queue that is not frozen
 * starts them in order while fewer than "parallel" of its jobs are running or
 * suspended. An item makes room for the next however it ends: a failure does
 * not stop the queue. An item whose session is being verified holds back its
 * own queue only; while there is no room for an operation, no file system job
 * starts. The queues and the directly started waiting jobs take turns, and a
 * due schedule makes its run in a turn of the latter, at most one at a turn: at
 * the limit on jobs the schedules and the queues get the free places in turn.
 * lftp_api_job_start() does not wait behind the items of queues. An item that
 * is refused when its turn comes is FAILED, and its record says why.
 *
 * Session and directory are fixed when the item is added, as under "Jobs":
 * a later lftp_api_session_cd() does not move it, a VERIFYING session accepts
 * no item (CONFLICT), and lftp_api_session_login(), _anon() and _close() make
 * the session's waiting items CANCELLED as well as its running ones.
 *
 * Editing: positions count from 0 among the waiting items; -1, or one past the
 * end, is the end. lftp_api_queue_move() moves a waiting item inside its queue
 * (to_queue_id NULL or "") or to another; "position" is the one that it has
 * afterwards. lftp_api_queue_remove() makes a waiting item CANCELLED, as
 * lftp_api_job_kill() does; its record stays. An item that has started can be
 * neither moved nor removed. lftp_api_queue_freeze() starts nothing more, and
 * running jobs go on; lftp_api_queue_start() undoes it. A lower "parallel"
 * stops nothing. lftp_api_queue_delete() makes the waiting items CANCELLED;
 * running and suspended jobs go on and keep the id in queue_id, which then
 * names no queue.
 *
 * Records are those of jobs (see "Jobs" above), and waiting items are not among
 * them. After a successful remove or kill of a waiting item, NOT_FOUND for its
 * id means that it was cancelled and its record has been dropped to make room,
 * which does not happen while it is the newest job that was cancelled before it
 * started.
 *
 * Refusals: NOT_FOUND for an unknown queue, job or session id. CONFLICT for
 * move or remove of a job that does not wait in a queue. POLICY_DENIED for move
 * or remove of a job of the command line. INVALID_ARGUMENT for an empty id, a
 * position below -1, a negative offset or max_count, and a name or "parallel"
 * outside the limits.
 * Otherwise lftp_api_queue_add() refuses an action as lftp_api_job_start() does
 * (the number of jobs that have not ended does not refuse an item), and by the
 * limits below. A name need not be unique.
 *
 * Limits (per context):
 *
 *   limit                                   value       when reached
 *   queues                                  64          create: RATE_LIMITED
 *   waiting items over all queues           10000       add: RATE_LIMITED
 *   parameters of jobs and schedules that   16 MiB      add, start:
 *     have not ended, waiting items included              PAYLOAD_TOO_LARGE
 *   running or suspended jobs of one queue  1 to 16     INVALID_ARGUMENT;
 *     ("parallel")                                        create takes 0 as 1
 *   running and suspended jobs, and         256         queues wait, sleeps too
 *     waiting ones that are in no queue
 *   name                                    256 bytes,  INVALID_ARGUMENT
 *                                           no control
 *                                           characters
 *   items of one lftp_api_queue_items()     10000       a larger max_count counts
 *     call                                              as 10000; 0: up to 1000
 *
 * Sealing: lftp_api_queue_create(), _delete(), _add(), _move(), _remove(),
 * _freeze(), _start() and _set_parallel() seal the policy, also when they are
 * then refused. A call refused for a NULL ctx, queue_id, job_id, action or out
 * parameter does not seal. lftp_api_queue_list(), _items() and the free
 * functions never seal.
 *
 * Ownership: as under "Jobs". The name and the action are copied during the
 * call. Free a queue with lftp_api_queue_free(), a list of queues with
 * lftp_api_queue_array_free(), and items with lftp_api_job_free() or
 * lftp_api_job_array_free(). Out parameters are mandatory and set to 0 on
 * entry; an empty list is LFTP_API_OK with NULL and 0.
 */
typedef struct lftp_api_queue {
   const char *queue_id;
   const char *name;              /* "" if none was given */
   int frozen;
   int parallel;
   long long waiting;             /* items that have not started */
   long long active;              /* its jobs that are running or suspended */
} lftp_api_queue_t;

/* name may be NULL; parallel 0 is 1; a frozen queue starts nothing until
 * lftp_api_queue_start(). A password in a URL in the name is stored and
 * returned as "***" (a name that this makes too long is cut to 256 bytes). Not
 * every password is recognised, here or in other masked text. For example, one
 * with a raw "/" and only digits before it ("ftp://u:12/34@host/") reads like a
 * port and a path and stays as written (with "%2F" for the "/" it is masked),
 * and so does one in a percent-encoded nested URL ("ftp%3A%2F%2Fu%3Apw%40h"). */
lftp_api_err_t lftp_api_queue_create(
   lftp_api_ctx_t *ctx, const char *name, int parallel, int frozen, lftp_api_queue_t **out_queue);
lftp_api_err_t lftp_api_queue_delete(lftp_api_ctx_t *ctx, const char *queue_id);
/* All queues, in order of creation. */
lftp_api_err_t lftp_api_queue_list(
   lftp_api_ctx_t *ctx, lftp_api_queue_t **out_items, size_t *out_count);
/* The waiting items in their order. offset and max_count as in
 * lftp_api_job_list(). */
lftp_api_err_t lftp_api_queue_items(
   lftp_api_ctx_t *ctx, const char *queue_id, long offset, long max_count,
   lftp_api_job_t **out_items, size_t *out_count);
lftp_api_err_t lftp_api_queue_add(
   lftp_api_ctx_t *ctx, const char *queue_id, const lftp_api_action_t *action, long position,
   lftp_api_job_t **out_job);
lftp_api_err_t lftp_api_queue_move(
   lftp_api_ctx_t *ctx, const char *job_id, const char *to_queue_id, long position);
lftp_api_err_t lftp_api_queue_remove(lftp_api_ctx_t *ctx, const char *job_id);
lftp_api_err_t lftp_api_queue_freeze(lftp_api_ctx_t *ctx, const char *queue_id);
lftp_api_err_t lftp_api_queue_start(lftp_api_ctx_t *ctx, const char *queue_id);
/* 1 to 16. */
lftp_api_err_t lftp_api_queue_set_parallel(lftp_api_ctx_t *ctx, const char *queue_id, int parallel);

void lftp_api_queue_free(lftp_api_queue_t *queue);
void lftp_api_queue_array_free(lftp_api_queue_t *items, size_t count);

/*
 * Schedules.
 *
 * A schedule keeps an action and makes a job from it for each of its runs: once
 * ("at") or again and again ("repeat"). lftp_api_schedule_create() takes the
 * action, checks it as lftp_api_job_start() does and returns the schedule; it
 * makes no job yet. Only lftp_api_ctx_step() makes runs, so a caller goes on
 * stepping while a schedule has not ended. A run is a job (see "Jobs" above)
 * with the schedule's id in schedule_id and "" in queue_id. These schedules
 * belong to the context. Their ids are "sched-<n>", never used again in a
 * context.
 *
 * Parameters. A zeroed struct is one run at once.
 *
 *   field      repeat 0 ("at")              repeat not 0
 *   at_sec     the time of the run in       the time of the first run;
 *              seconds since the Epoch;     0: at once
 *              0 or a past time: at once
 *   delay_ms   must be 0                    100 ms to 365 days, from the end of
 *                                           a run to the next
 *   max_count  must be 0                    the most runs; 0: no limit
 *   stop       must be ..._ALWAYS           ..._ALWAYS: no result ends it,
 *                                           ..._UNTIL_OK: ends after a run that
 *                                           is DONE, ..._WHILE_OK: ends after a
 *                                           run that FAILED
 *
 * at_sec is 0 to LLONG_MAX/1000 and max_count 0 or more (negative values are
 * INVALID_ARGUMENT, as is a larger at_sec).
 *
 * at_sec follows the wall clock and delay_ms a monotonic one, so a change of
 * the clock makes no burst of runs.
 *
 * Runs: they never overlap. Each is made anew from the action, so what is
 * checked when a job starts is checked for every run. Session and directory are
 * those of the creation, as under "Jobs". A run that has to wait is one run;
 * the next one follows after it has ended. A run that is refused (by the
 * policy, or for its directory) is FAILED and fails alone: its record says why
 * (of the ended runs of all schedules only the last one is sure not to be
 * dropped for room, see "Jobs") and the schedule goes on as "stop" says. With
 * LFTP_API_REPEAT_ALWAYS it is made again, delay_ms (at least 100 ms) after
 * each failure, until max_count or a delete; many such schedules can overwrite
 * the event ring within seconds.
 *
 * End: a schedule ends after its one run; a "repeat" after max_count runs, by
 * "stop", or when a run is CANCELLED, as by lftp_api_job_kill().
 * lftp_api_session_login(), _anon() and _close() end the session's schedules.
 * Only lftp_api_schedule_delete() stops a schedule reliably: a kill of a run
 * whose operation is already over is CONFLICT, the run keeps its result and a
 * "repeat" goes on. An ended schedule makes no more jobs and stays listed, with
 * "ended" 1, until it is deleted or its place is needed. A delete makes a
 * WAITING run CANCELLED; a RUNNING or SUSPENDED one goes on and keeps the id in
 * schedule_id, which then names no schedule. The records of its runs stay, as
 * records of runs (see "Jobs").
 *
 * What lftp_api_schedule_list() returns: "runs" counts the jobs made so far.
 * last_job_id is the job of the last run, "" before the first; its record may
 * be gone. last_state is the lftp_api_job_state_t of that job, also while it
 * has not ended; -1 before the first run. next_run_ms is the time of the next
 * run in milliseconds since the Epoch; for a run that goes by at_sec it is
 * at_sec * 1000, also when that is past. It is -1 while a run has not ended,
 * after the end, and while a run is due but there are too many jobs.
 *
 * Refusals: NOT_FOUND for an unknown schedule or session id. INVALID_ARGUMENT
 * for a value outside the table and for an empty id. Otherwise
 * lftp_api_schedule_create() is refused as lftp_api_job_start() is except for
 * the limit on jobs (see the table), a session that is VERIFYING included
 * (CONFLICT), and by the limits below.
 *
 * Limits (per context):
 *
 *   limit                                   value       when reached
 *   schedules, ended ones included          256         the one that ended
 *                                                       longest ago goes; with
 *                                                       none ended, create:
 *                                                       RATE_LIMITED
 *   parameters of jobs and schedules that   16 MiB      create:
 *     have not ended                                      PAYLOAD_TOO_LARGE
 *   jobs that have not ended (see "Jobs")   256         a due schedule makes
 *                                                       its job when there is
 *                                                       room, in turn with
 *                                                       the queues
 *   finished records of one schedule        10          older ones are dropped
 *
 * Sealing: lftp_api_schedule_create() and _delete() seal the policy, also when
 * they are then refused. A call refused for a NULL ctx, action, params,
 * schedule_id or out parameter does not seal. lftp_api_schedule_list() and the
 * free functions never seal.
 *
 * Ownership: as under "Jobs". The action and the parameters are copied during
 * the call. Free a schedule with lftp_api_schedule_free() and a list with
 * lftp_api_schedule_array_free(). Out parameters are mandatory and set to 0 on
 * entry; an empty list is LFTP_API_OK with NULL and 0.
 */
typedef enum lftp_api_repeat_stop {
   LFTP_API_REPEAT_ALWAYS = 0,
   LFTP_API_REPEAT_UNTIL_OK = 1,
   LFTP_API_REPEAT_WHILE_OK = 2
} lftp_api_repeat_stop_t;

typedef struct lftp_api_schedule_params {
   int repeat;                    /* 0: "at"; else "repeat" */
   long long at_sec;              /* seconds since the Epoch; 0: at once */
   long long delay_ms;            /* "repeat" only, as are the two below */
   long max_count;
   lftp_api_repeat_stop_t stop;
} lftp_api_schedule_params_t;

typedef struct lftp_api_schedule {
   const char *schedule_id;
   const char *type;              /* that of its jobs: "fs.mkdir", "sleep", ... */
   const char *label;             /* for people, never parsed; passwords masked */
   const char *session_id;        /* "" for a sleep */
   lftp_api_schedule_params_t params;
   long runs;
   const char *last_job_id;
   int last_state;                /* lftp_api_job_state_t; -1: no run yet */
   long long next_run_ms;
   int ended;
} lftp_api_schedule_t;

lftp_api_err_t lftp_api_schedule_create(
   lftp_api_ctx_t *ctx, const lftp_api_action_t *action, const lftp_api_schedule_params_t *params,
   lftp_api_schedule_t **out_schedule);
lftp_api_err_t lftp_api_schedule_delete(lftp_api_ctx_t *ctx, const char *schedule_id);
/* All schedules, in order of creation. */
lftp_api_err_t lftp_api_schedule_list(
   lftp_api_ctx_t *ctx, lftp_api_schedule_t **out_items, size_t *out_count);

void lftp_api_schedule_free(lftp_api_schedule_t *schedule);
void lftp_api_schedule_array_free(lftp_api_schedule_t *items, size_t count);

/*
 * Events.
 *
 * The context records what happens in a ring that the caller reads with a
 * cursor; nothing calls back. Nothing is recorded until
 * lftp_api_events_enable() names the types. That mask belongs to the context:
 * several readers of one context enable the union of what they need, and each
 * filters with the mask of lftp_api_events_read(). A new enable replaces the
 * mask and the progress interval (both or, when one is refused, neither);
 * stored events stay.
 *
 *   LFTP_API_EVENT_       subject_id    text                     numbers
 *   JOB_CREATED           job id        the label                the job's
 *   JOB_STATE_CHANGED     job id        "running", "suspended",  the job's
 *                                       "done", "failed",
 *                                       "cancelled"
 *   JOB_PROGRESS          job id        ""                       the job's
 *   JOB_COMPLETED         job id        ""                       the job's
 *   JOB_FAILED            job id        the error message        the job's
 *   QUEUE_UPDATED         queue id      "created", "deleted",    items_total:
 *                                       "item_added",            the waiting
 *                                       "item_removed",          items
 *                                       "item_moved", "frozen",
 *                                       "started", "parallel"
 *   SETTING_CHANGED       setting name  ""
 *   SESSION_CONNECTED     session id    ""
 *   SESSION_DISCONNECTED  session id    ""
 *
 * A number is -1 where the table names none and where it is unknown. A job's
 * numbers are bytes_done, bytes_total, rate_bps, eta_sec and items_done, which
 * is items_ok + items_failed of a file system job. time_ms is in milliseconds
 * since the Epoch. Text holds no password. job_type is the job's type in the
 * five JOB_ events, as lftp_api_job_t.type gives it, and "" in the others.
 *
 * Jobs: a new job gives job.created, and each later change of its state gives
 * job.state_changed; DONE adds job.completed and FAILED adds job.failed after
 * it, CANCELLED nothing more. Schedules have no events of their own: their
 * runs are jobs. Jobs of the command line have none.
 *
 * Progress: running and suspended jobs are sampled every progress_interval_ms,
 * and job.progress is recorded only when a number changed. The ring keeps one
 * per job: a newer one replaces it, under a new sequence number. The last
 * numbers of a job come with its state events.
 *
 * Queues: "item_removed" says that an item no longer waits (it started, was
 * cancelled or was refused). "item_moved" is given for both queues. Deleting a
 * queue gives "deleted" and no "item_removed" for its items.
 *
 * Settings: the name only, without a closure; read the value with
 * lftp_api_settings_get(). Settings belong to the process, so changes by other
 * contexts, by the command line and by lftp itself (some on a server's say-so,
 * as http:cookie) are events too. A batch that fails also reports the changes
 * that it takes back. The ring keeps only the last setting.changed of a
 * setting.
 *
 * Sessions: a session counts as connected while its own connection, its idle
 * one or that of one of its running operations is connected and logged in.
 * Only lftp_api_ctx_step() looks: a short connection can be missed. A session
 * that is connected when session events are switched on gives session.connected
 * at the next step; an FTP session that then waits for an answer gives it only
 * once its connection is seen idle or moving data, or not at all.
 * Sessions of the same site and login share connections, so an operation of one
 * session can take the idle connection of another: "disconnected" for one, then
 * "connected" for the other. An HTTP or HTTPS session, and an HFTP one without
 * a user name, follows its socket, which the server and lftp close often: pairs
 * of events around each request are normal. For https "connected" can come
 * before the TLS handshake has ended. With a user name an HFTP session logs in
 * at the proxy and may never be reported as connected. A file: session is never
 * connected.
 *
 * Reading: sequence numbers start at 1, grow and are never used again in a
 * context; they have gaps where a newer progress or setting event replaced an
 * older one. lftp_api_events_read() returns copies of the stored events after
 * after_seq (0: from the start) whose type is in mask, oldest first.
 * *out_next_seq is the cursor for the next call: the number of the last event
 * returned when max_count cut the answer, else the last number recorded. So it
 * also passes over the types that "mask" leaves out, and a later read with a
 * wider mask from that cursor does not see them. *out_lost counts the events
 * after after_seq, of every type, that the ring has dropped for its limits or
 * because events were disabled; replaced ones are not counted. In rare cases
 * (very many replaced events between the dropped ones) it is an upper bound.
 * When it is not 0, read the state again with lftp_api_job_list() and the other
 * reads.
 *
 * lftp_api_events_disable() stops recording and drops the stored events.
 * Reading stays allowed: it returns no events, and *out_lost counts the dropped
 * ones after the cursor. The numbers go on after the next enable.
 *
 * Arguments: "mask" is LFTP_API_EVENT_* bits, at least one and no others (for
 * enable and read); progress_interval_ms is 0 (500) or 250 to 10000; max_count
 * is 0 (up to 1000) to 10000; after_seq is at most the last number recorded.
 * Anything else is INVALID_ARGUMENT, a max_count above 10000 too (the lists of
 * jobs, queue items and entries take it as 10000).
 *
 * Limits (per context):
 *
 *   limit            value             when reached
 *   stored events    4096, 4 MiB       the oldest go, counted in *out_lost
 *   text             1024 bytes        cut
 *   subject_id       256 bytes         cut
 *
 * Sealing: none of these calls seals.
 *
 * Ownership: free the array with lftp_api_event_array_free(); it stays valid
 * after lftp_api_ctx_destroy(). All four out parameters of
 * lftp_api_events_read() are mandatory and set to 0 on entry, the next cursor
 * too: keep your own until the call is LFTP_API_OK. An empty answer is
 * LFTP_API_OK with *out_events NULL and *out_count 0.
 *
 * A read loop:
 *
 *   unsigned long long cursor = 0;
 *   lftp_api_events_enable(ctx, LFTP_API_EVENT_ALL, 0);
 *   while(running) {
 *      lftp_api_event_t *events = NULL;
 *      size_t count = 0;
 *      unsigned long long next = 0, lost = 0;
 *      lftp_api_ctx_step(ctx);
 *      if(lftp_api_events_read(ctx, cursor, LFTP_API_EVENT_ALL, 0,
 *                              &events, &count, &next, &lost) != LFTP_API_OK)
 *         break;
 *      if(lost)
 *         read_the_state_again(ctx);
 *      for(size_t i = 0; i < count; i++)
 *         handle(&events[i]);
 *      lftp_api_event_array_free(events, count);
 *      cursor = next;
 *      poll(NULL, 0, 10);
 *   }
 */
typedef enum lftp_api_event_type {
   LFTP_API_EVENT_JOB_CREATED = 1 << 0,
   LFTP_API_EVENT_JOB_STATE_CHANGED = 1 << 1,
   LFTP_API_EVENT_JOB_PROGRESS = 1 << 2,
   LFTP_API_EVENT_JOB_COMPLETED = 1 << 3,
   LFTP_API_EVENT_JOB_FAILED = 1 << 4,
   LFTP_API_EVENT_QUEUE_UPDATED = 1 << 5,
   LFTP_API_EVENT_SETTING_CHANGED = 1 << 6,
   LFTP_API_EVENT_SESSION_CONNECTED = 1 << 7,
   LFTP_API_EVENT_SESSION_DISCONNECTED = 1 << 8,
   LFTP_API_EVENT_ALL = (1 << 9) - 1
} lftp_api_event_type_t;

typedef struct lftp_api_event {
   unsigned long long seq;
   lftp_api_event_type_t type;    /* one bit */
   long long time_ms;
   const char *subject_id;
   const char *text;
   const char *job_type;          /* of a job event: as lftp_api_job_t.type; else "" */
   long long bytes_done;
   long long bytes_total;
   long long rate_bps;
   long long eta_sec;
   long long items_done;
   long long items_total;
} lftp_api_event_t;

lftp_api_err_t lftp_api_events_enable(lftp_api_ctx_t *ctx, unsigned mask, long progress_interval_ms);
lftp_api_err_t lftp_api_events_disable(lftp_api_ctx_t *ctx);
lftp_api_err_t lftp_api_events_read(
   lftp_api_ctx_t *ctx, unsigned long long after_seq, unsigned mask, long max_count,
   lftp_api_event_t **out_events, size_t *out_count,
   unsigned long long *out_next_seq, unsigned long long *out_lost);

void lftp_api_event_array_free(lftp_api_event_t *events, size_t count);

#ifdef __cplusplus
}
#endif

#endif /* LFTP_API_H */
