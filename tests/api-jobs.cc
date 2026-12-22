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
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "lftp/api.h"
#include "api/ApiAction.h"
#include "api/ApiEventBus.h"
#include "api/ApiPolicy.h"
#include "api/BookmarkAliasCacheService.h"
#include "api/FilesystemService.h"
#include "api/SessionSlotService.h"
#include "FileAccess.h"
#include "Ref.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "xarray.h"
#include "xstring.h"

char *program_name;

using namespace lftp_api;

#define CHECK(c) do { if(!(c)) { (void)fprintf(stderr, "check failed: %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while(0)

static void publish(ApiEventBus &bus, ApiEventType type, const char *id, const char *text = "")
{
   ApiEvent e;
   e.type = type;
   e.subject_id.set(id);
   e.text.set(text);
   bus.Publish(e);
}

// Static arrays in turn: clang-analyzer reports a false VirtualCall positive
// when a populated local xarray_p is destroyed (see api-fs-local.cc).
static xarray_p<ApiEvent> &scratch()
{
   static xarray_p<ApiEvent> pool[16];
   static unsigned used;
   return pool[used++ % 16];
}

struct ReadResult {
   xarray_p<ApiEvent> &ev;
   unsigned long long next, lost;
   lftp_api_err_t code;
   ReadResult(const ApiEventBus &bus, unsigned long long after, unsigned mask = API_EVENT_ALL, long max = 0)
      : ev(scratch()), next(77), lost(77)
   {
      code = bus.Read(after, mask, max, ev, &next, &lost).code;
   }
};

static void test_order_and_copies()
{
   ApiEventBus bus;
   CHECK(!bus.Wants(API_EVENT_JOB_CREATED));
   publish(bus, API_EVENT_JOB_CREATED, "j0");
   CHECK(bus.Count() == 0 && bus.LastSeq() == 0 && bus.BytesInUse() == 0);
   CHECK(bus.Enable(API_EVENT_ALL).ok());

   ApiEvent src;
   src.type = API_EVENT_JOB_CREATED;
   src.subject_id.set("j1");
   src.bytes_done = 5;
   bus.Publish(src);
   src.subject_id.set("changed");
   src.bytes_done = 9;
   publish(bus, API_EVENT_QUEUE_UPDATED, 0, 0);

   ReadResult r(bus, 0);
   CHECK(r.code == LFTP_API_OK && r.ev.count() == 2 && r.next == 2 && r.lost == 0);
   CHECK(r.ev[0]->seq == 1 && r.ev[0]->type == API_EVENT_JOB_CREATED);
   CHECK(r.ev[0]->subject_id.eq("j1") && r.ev[0]->text.eq("") && r.ev[0]->bytes_done == 5);
   CHECK(r.ev[0]->bytes_total == -1 && r.ev[0]->rate_bps == -1 && r.ev[0]->eta_sec == -1);
   CHECK(r.ev[0]->items_done == -1 && r.ev[0]->items_total == -1);
   CHECK(r.ev[0]->time_ms / 1000 >= (long long)time(0) - 5);
   CHECK(r.ev[1]->seq == 2 && r.ev[1]->subject_id.eq("") && r.ev[1]->text.eq(""));

   r.ev[0]->subject_id.set("mine");
   ReadResult again(bus, 0);
   CHECK(again.ev[0]->subject_id.eq("j1"));

   ApiEvent copy(*again.ev[0]);
   ApiEvent assigned;
   assigned = copy;
   CHECK(assigned.seq == 1 && assigned.subject_id.eq("j1") && assigned.bytes_done == 5);
}

static void test_masks_counts_and_errors()
{
   ApiEventBus bus;
   CHECK(bus.Enable(0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(bus.Enable(API_EVENT_ALL + 1).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(!bus.Wants(API_EVENT_JOB_CREATED));
   CHECK(bus.Enable(API_EVENT_JOB_CREATED | API_EVENT_JOB_FAILED).ok());
   CHECK(bus.Enable(1u << 20).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(bus.Wants(API_EVENT_JOB_FAILED) && !bus.Wants(API_EVENT_QUEUE_UPDATED));
   publish(bus, API_EVENT_QUEUE_UPDATED, "q");
   CHECK(bus.Count() == 0 && bus.LastSeq() == 0);
   for(int i = 0; i < 5; i++)
      publish(bus, i == 2 ? API_EVENT_JOB_FAILED : API_EVENT_JOB_CREATED, "j");

   ReadResult cut(bus, 0, API_EVENT_ALL, 2);
   CHECK(cut.ev.count() == 2 && cut.next == 2);
   ReadResult rest(bus, cut.next, API_EVENT_ALL, 3);
   CHECK(rest.ev.count() == 3 && rest.ev[0]->seq == 3 && rest.next == 5);

   // max_count reached, but nothing else matches: the cursor goes to the end
   ReadResult one(bus, 0, API_EVENT_JOB_FAILED, 1);
   CHECK(one.ev.count() == 1 && one.ev[0]->seq == 3 && one.next == 5);
   ReadResult none(bus, 1, API_EVENT_QUEUE_UPDATED);
   CHECK(none.code == LFTP_API_OK && none.ev.count() == 0 && none.next == 5 && none.lost == 0);

   const unsigned bad_mask[] = { 0, API_EVENT_ALL + 1 };
   for(int i = 0; i < 2; i++) {
      ReadResult r(bus, 0, bad_mask[i]);
      CHECK(r.code == LFTP_API_ERR_INVALID_ARGUMENT && r.ev.count() == 0 && r.next == 0 && r.lost == 0);
   }
   ReadResult neg(bus, 0, API_EVENT_ALL, -1), big(bus, 0, API_EVENT_ALL, 10001), future(bus, 6);
   CHECK(neg.code == LFTP_API_ERR_INVALID_ARGUMENT && neg.next == 0 && neg.lost == 0);
   CHECK(big.code == LFTP_API_ERR_INVALID_ARGUMENT && big.next == 0);
   CHECK(future.code == LFTP_API_ERR_INVALID_ARGUMENT && future.next == 0 && future.lost == 0);
   ReadResult max_ok(bus, 5, API_EVENT_ALL, 10000);
   CHECK(max_ok.code == LFTP_API_OK && max_ok.next == 5);

   // a failing call empties an output that was in use
   unsigned long long next = 9, lost = 9;
   CHECK(!bus.Read(0, 0, 0, cut.ev, &next, &lost).ok());
   CHECK(cut.ev.count() == 0 && next == 0 && lost == 0);
}

static void test_eviction_and_disable()
{
   ApiEventBus bus(3);
   CHECK(bus.Enable(API_EVENT_ALL).ok());
   for(int i = 0; i < 10; i++)
      publish(bus, API_EVENT_JOB_CREATED, "j");
   CHECK(bus.Count() == 3 && bus.LastSeq() == 10);
   for(unsigned c = 0; c <= 10; c++) {
      ReadResult r(bus, c);
      CHECK(r.lost == (c < 7 ? 7 - c : 0));
      CHECK(r.ev.count() == (c < 7 ? 3 : (int)(10 - c)));
   }
   bus.Disable();
   CHECK(bus.Count() == 0 && bus.BytesInUse() == 0 && bus.LastSeq() == 10);
   publish(bus, API_EVENT_JOB_CREATED, "j");
   CHECK(bus.Count() == 0 && bus.LastSeq() == 10);
   CHECK(bus.Enable(API_EVENT_ALL).ok());
   publish(bus, API_EVENT_JOB_CREATED, "j");
   ReadResult r(bus, 4);
   CHECK(r.ev.count() == 1 && r.ev[0]->seq == 11 && r.next == 11 && r.lost == 6);
}

static void test_bytes_and_cuts()
{
   const long long one = sizeof(ApiEvent) + 2 + 1001;
   ApiEventBus bus(100, 3 * one);
   CHECK(bus.Enable(API_EVENT_ALL).ok());
   char text[3000];
   memset(text, 'x', sizeof(text));
   text[1000] = 0;
   for(int i = 0; i < 5; i++)
      publish(bus, API_EVENT_JOB_CREATED, "j", text);
   CHECK(bus.Count() == 3 && bus.BytesInUse() == 3 * one);
   ReadResult r(bus, 0);
   CHECK(r.lost == 2 && r.ev[0]->seq == 3);

   // one event always fits
   ApiEventBus tiny(0, 0);
   CHECK(tiny.Enable(API_EVENT_ALL).ok());
   publish(tiny, API_EVENT_JOB_CREATED, "a", text);
   publish(tiny, API_EVENT_JOB_PROGRESS, "b", text);
   CHECK(tiny.Count() == 1 && ReadResult(tiny, 0).ev[0]->subject_id.eq("b"));

   // a two-byte character over the limit, a four-byte one over the id's limit
   ApiEventBus cut;
   CHECK(cut.Enable(API_EVENT_ALL).ok());
   memset(text, 'x', sizeof(text));
   memcpy(text + 1023, "\xc3\xa9tail", sizeof("\xc3\xa9tail"));
   char id[300];
   memset(id, 'i', sizeof(id));
   memcpy(id + 253, "\xf0\x9f\x98\x80", sizeof("\xf0\x9f\x98\x80"));
   publish(cut, API_EVENT_JOB_CREATED, id, text);
   memcpy(text + 1022, "\xc3\xa9tail", sizeof("\xc3\xa9tail"));
   publish(cut, API_EVENT_JOB_CREATED, "j", text);
   ReadResult c(cut, 0);
   CHECK(c.ev[0]->text.length() == 1023 && c.ev[0]->subject_id.length() == 253);
   CHECK(c.ev[1]->text.length() == 1024 && !strcmp(c.ev[1]->text.get() + 1022, "\xc3\xa9"));
}

static void test_progress()
{
   ApiEventBus bus(8);
   CHECK(bus.Enable(API_EVENT_ALL).ok());
   publish(bus, API_EVENT_JOB_PROGRESS, "a");             // 1
   publish(bus, API_EVENT_JOB_STATE_CHANGED, "a");        // 2
   publish(bus, API_EVENT_JOB_PROGRESS, "b");             // 3
   publish(bus, API_EVENT_JOB_PROGRESS, "a", "newer");    // 4 replaces 1
   publish(bus, API_EVENT_JOB_PROGRESS, "b");             // 5 replaces 3
   publish(bus, API_EVENT_JOB_STATE_CHANGED, "b");        // 6
   publish(bus, API_EVENT_JOB_PROGRESS, "a");             // 7 replaces 4
   ReadResult r(bus, 0);
   CHECK(bus.Count() == 4 && r.lost == 0 && r.next == 7);
   CHECK(r.ev[0]->seq == 2 && r.ev[1]->seq == 5 && r.ev[2]->seq == 6 && r.ev[3]->seq == 7);
   for(int i = 0; i < 100; i++)
      publish(bus, API_EVENT_JOB_PROGRESS, i & 1 ? "a" : "b");
   ReadResult after(bus, 0);
   CHECK(bus.Count() == 4 && after.lost == 0 && after.ev[1]->type == API_EVENT_JOB_STATE_CHANGED);
   // progress of an evicted or dropped job starts a new entry
   for(int i = 0; i < 8; i++)
      publish(bus, API_EVENT_QUEUE_UPDATED, "q");
   publish(bus, API_EVENT_JOB_PROGRESS, "a");
   CHECK(bus.Count() == 8);
   bus.Disable();
   CHECK(bus.Enable(API_EVENT_ALL).ok());
   publish(bus, API_EVENT_JOB_PROGRESS, "a");
   CHECK(bus.Count() == 1);
}

// Many holes in the evicted range: the history is merged, `lost` is then an upper bound.
static void test_lost_bound()
{
   ApiEventBus bus(2);
   CHECK(bus.Enable(API_EVENT_ALL).ok());
   static bool evicted[20000];
   unsigned long long kept[2], progress_seq = 0;
   int nkept = 0;
   for(int i = 0; i < 9000; i++) {
      // two progress events for one job, then a state change: the second one
      // replaces the first, which leaves a hole in the numbers
      const bool is_progress = (i % 3 != 2);
      publish(bus, is_progress ? API_EVENT_JOB_PROGRESS : API_EVENT_JOB_CREATED, "p");
      ReadResult now(bus, 0);
      // what was stored and is gone, but was not replaced, was evicted
      for(int k = 0; k < nkept; k++) {
         bool there = false;
         for(int j = 0; j < now.ev.count(); j++)
            there = there || now.ev[j]->seq == kept[k];
         if(!there && !(is_progress && kept[k] == progress_seq))
            evicted[kept[k]] = true;
      }
      nkept = now.ev.count();
      CHECK(nkept <= 2);
      for(int j = 0; j < nkept; j++)
         kept[j] = now.ev[j]->seq;
      if(is_progress)
         progress_seq = bus.LastSeq();
   }
   const unsigned long long seq = bus.LastSeq();
   CHECK(seq == 9000);
   unsigned long long real = 0, above = 0;
   for(unsigned long long c = seq; ; c--) {
      ReadResult r(bus, c, API_EVENT_ALL, 1);
      CHECK(r.lost >= real && r.lost <= seq - c);
      above += r.lost > real;
      if(seq - c < 500 || c == 0)
         CHECK(r.lost == real);   // recent cursors and the whole history are exact
      if(c == 0)
         break;
      real += evicted[c];
   }
   CHECK(above > 0);   // the history really was merged
}

// xorshift with a fixed seed: the same run every time.
static int rnd()
{
   static unsigned x = 12345;
   x ^= x << 13;
   x ^= x >> 17;
   x ^= x << 5;
   return static_cast<int>(x >> 1);
}

struct ModelEvent {
   unsigned long long seq;
   int type;
   int subject;
   long long bytes;
};

static void test_random_against_model()
{
   const int max_events = 12;
   const long long max_bytes = 10 * (long long)sizeof(ApiEvent);
   ApiEventBus bus(max_events, max_bytes);
   static ModelEvent stored[64];
   static unsigned long long gone[8000];
   int n = 0, ngone = 0;
   unsigned long long seq = 0;
   unsigned mask = 0;
   long long bytes = 0;
   static const char *const ids[] = { "a", "bb", "ccc", "dddd" };
   char text[200];
   for(int step = 0; step < 4000; step++) {
      const int what = rnd() % 100;
      if(what < 2) {
         bus.Disable();
         mask = 0;
         for(int i = 0; i < n; i++)
            gone[ngone++] = stored[i].seq;
         n = 0;
         bytes = 0;
      } else if(what < 8) {
         mask = (rnd() % 4) ? API_EVENT_ALL : 1 + rnd() % API_EVENT_ALL;
         CHECK(bus.Enable(mask).ok());
      } else if(what < 70) {
         ModelEvent m;
         m.type = 1 << (rnd() % 4);
         m.subject = rnd() % 4;
         const int len = rnd() % 150;
         memset(text, 't', len);
         text[len] = 0;
         publish(bus, (ApiEventType)m.type, ids[m.subject], text);
         if(!(mask & m.type))
            continue;
         m.seq = ++seq;
         m.bytes = static_cast<long long>(sizeof(ApiEvent)) + m.subject + 2 + len + 1;
         for(int i = 0; i < n && m.type == API_EVENT_JOB_PROGRESS; i++) {
            if(stored[i].type == m.type && stored[i].subject == m.subject) {
               bytes -= stored[i].bytes;
               memmove(stored + i, stored + i + 1, (--n - i) * sizeof(m));
               break;
            }
         }
         stored[n++] = m;
         bytes += m.bytes;
         while(n > 1 && (n > max_events || bytes > max_bytes)) {
            gone[ngone++] = stored[0].seq;
            bytes -= stored[0].bytes;
            memmove(stored, stored + 1, --n * sizeof(m));
         }
      } else {
         const unsigned long long after = seq ? (unsigned long long)rnd() % (seq + 1) : 0;
         const unsigned want = 1 + rnd() % API_EVENT_ALL;
         const long max = 1 + rnd() % 6;
         ReadResult r(bus, after, want, max);
         CHECK(r.code == LFTP_API_OK);
         unsigned long long lost = 0, next = seq;
         for(int i = 0; i < ngone; i++)
            lost += gone[i] > after;
         int got = 0;
         for(int i = 0; i < n; i++) {
            if(stored[i].seq <= after || !(stored[i].type & want))
               continue;
            if(got == max) {
               next = r.ev[got - 1]->seq;
               break;
            }
            CHECK(got < r.ev.count() && r.ev[got]->seq == stored[i].seq);
            CHECK(r.ev[got]->type == stored[i].type && r.ev[got]->subject_id.eq(ids[stored[i].subject]));
            got++;
         }
         CHECK(r.ev.count() == got && r.next == next && r.lost == lost);
      }
      CHECK(bus.Count() == n && bus.BytesInUse() == bytes && bus.LastSeq() == seq);
   }
}

// ---- typed actions (ApiAction) ---------------------------------------------

static const char *S(const char *s)
{
   return s ? s : "";
}

static void make_dir(const xstring &path)
{
   CHECK(mkdir(path, 0700) == 0);
}

static void join_path(xstring &out, const xstring &dir, const char *name)
{
   out.setf("%s/%s", dir.get(), name);
}

static void write_file(const xstring &dir, const char *name)
{
   xstring p;
   join_path(p, dir, name);
   int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0600);
   CHECK(fd >= 0);
   CHECK(write(fd, "x\n", 2) == 2);
   CHECK(close(fd) == 0);
}

// Removes a tree without following a link. Test clean-up only.
static void remove_all(const char *path)
{
   struct stat st;
   if(lstat(path, &st) != 0)
      return;
   if(S_ISDIR(st.st_mode)) {
      DIR *dir = opendir(path);
      CHECK(dir != 0);
      struct dirent *de;
      while((de = readdir(dir)) != 0) {
         if(!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
         xstring child;
         child.setf("%s/%s", path, de->d_name);
         remove_all(child);
      }
      CHECK(closedir(dir) == 0);
      CHECK(rmdir(path) == 0);
   } else {
      CHECK(unlink(path) == 0);
   }
}

// The same content in "a" and "b": a change in the wrong directory would show.
static void make_tree(const xstring &dir)
{
   make_dir(dir);
   write_file(dir, "f1");
   write_file(dir, "f2");
   write_file(dir, "x.o");
   write_file(dir, "y.o");
   xstring p;
   join_path(p, dir, "d");
   make_dir(p);
   write_file(p, "inner");
   join_path(p, dir, "e");
   make_dir(p);
}

// 0 when there is nothing; otherwise the mode of lstat().
static mode_t mode_at(const xstring &dir, const char *name)
{
   xstring p;
   join_path(p, dir, name);
   struct stat st;
   return lstat(p, &st) == 0 ? st.st_mode : 0;
}

static bool exists(const xstring &dir, const char *name)
{
   return mode_at(dir, name) != 0;
}

// An allowed root holding the trees "a" and "b", and a file: session in "a".
// The policy is left unsealed: neither an action nor a start seals it.
struct ActionFx {
   xstring root, a, b, sid;
   ApiPolicy policy;
   BookmarkAliasCacheService bm;
   SessionSlotService sessions;
   FilesystemService fs;

   ActionFx() : bm(policy), sessions(policy, bm), fs(policy, sessions)
   {
      char tmpl[] = "/tmp/lftp-api-jobs-XXXXXX";
      CHECK(mkdtemp(tmpl) != 0);
      char *real = realpath(tmpl, 0);
      CHECK(real != 0);
      root.set(real);
      free(real);
      join_path(a, root, "a");
      join_path(b, root, "b");
      make_tree(a);
      make_tree(b);
      CHECK(policy.ClearAllowedLocalDirs().ok());
      CHECK(policy.AddAllowedLocalDir(root).ok());
      xstring url;
      url.setf("file://%s", a.get());
      ApiSessionOpenParams p;
      p.url_or_host.set(url);
      ApiSessionInfo info;
      CHECK(sessions.OpenSession(p, &info).ok());
      sid.set(S(info.session_id));
   }
   ~ActionFx()
   {
      CHECK(!policy.IsSealed());
      remove_all(root);
   }
   void Rebuild()
   {
      remove_all(a);
      remove_all(b);
      make_tree(a);
      make_tree(b);
   }
   void Cd(const char *dir)
   {
      ApiSessionInfo info;
      CHECK(sessions.ChangeRemoteDir(sid, dir, false, &info).ok());
   }
   int Operations()
   {
      static xarray_p<ApiFsOperation> list;
      CHECK(fs.ListOperations(list).ok());
      return list.count();
   }
   // Steps until the operation is over, checks that it did everything, and drops it.
   void Finish(const char *op_id)
   {
      ApiFsOperation op;
      for(int i = 0; i < 10000; i++) {
         CHECK(fs.GetOperation(op_id, &op).ok());
         if(op.state != LFTP_API_FS_RUNNING)
            break;
         SMTask::Schedule();
         fs.TickOperations();
         SMTask::CollectGarbage();
      }
      CHECK(op.state == LFTP_API_FS_DONE && op.items_failed == 0);
      CHECK(fs.ReleaseOperation(op_id).ok());
   }
};

// Memory of a caller: handed to an action, then overwritten and freed.
struct CallerMemory {
   void *block[32];
   size_t size[32];
   int n;
   CallerMemory() : n(0) {}
   ~CallerMemory() { Destroy(); }
   void *Take(size_t len)
   {
      CHECK(n < 32);
      block[n] = calloc(1, len);
      CHECK(block[n] != 0);
      size[n] = len;
      return block[n++];
   }
   const char *Str(const char *s)
   {
      if(!s)
         return 0;
      char *p = static_cast<char *>(Take(strlen(s) + 1));
      memcpy(p, s, strlen(s) + 1);
      return p;
   }
   const char *const *List(const char *first, const char *second, size_t *count)
   {
      const char **l = static_cast<const char **>(Take(2 * sizeof(char *)));
      l[0] = Str(first);
      l[1] = Str(second);
      *count = second ? 2 : 1;
      return l;
   }
   lftp_api_action_t *Action(lftp_api_action_kind_t kind, const char *sid)
   {
      lftp_api_action_t *act = static_cast<lftp_api_action_t *>(Take(sizeof(lftp_api_action_t)));
      act->kind = kind;
      act->session_id = Str(sid);
      return act;
   }
   void Destroy()
   {
      while(n > 0) {
         n--;
         memset(block[n], 'X', size[n]);
         free(block[n]);
      }
   }
};

static void expect_same(const ApiStatus &got, const ApiStatus &want, const char *what)
{
   if(got.code != want.code || strcmp(S(got.field), S(want.field)) != 0 || strcmp(S(got.message), S(want.message)) != 0) {
      (void)fprintf(stderr, "%s: %d \"%s\" \"%s\", wanted %d \"%s\" \"%s\"\n", what, static_cast<int>(got.code),
                    S(got.field), S(got.message), static_cast<int>(want.code), S(want.field), S(want.message));
      exit(1);
   }
}

static void expect_error(const ApiStatus &got, lftp_api_err_t code, const char *field)
{
   if(got.code != code || strcmp(S(got.field), field) != 0) {
      (void)fprintf(stderr, "got %d \"%s\" \"%s\", wanted %d \"%s\"\n", static_cast<int>(got.code), S(got.field),
                    S(got.message), static_cast<int>(code), field);
      exit(1);
   }
}

enum fs_case_t {
   C_MKDIR, C_MKDIR_P, C_RMDIR, C_RM, C_RM_R, C_MRM, C_MV, C_MMV, C_LN_S, C_LN, C_CHMOD, C_CHMOD_R, C_END
};

static lftp_api_action_t *build_case(fs_case_t c, CallerMemory &m, const char *sid)
{
   static const lftp_api_action_kind_t kinds[C_END] = {
      LFTP_API_ACTION_FS_MKDIR, LFTP_API_ACTION_FS_MKDIR, LFTP_API_ACTION_FS_RMDIR, LFTP_API_ACTION_FS_RM,
      LFTP_API_ACTION_FS_RM, LFTP_API_ACTION_FS_RM, LFTP_API_ACTION_FS_MV, LFTP_API_ACTION_FS_MMV,
      LFTP_API_ACTION_FS_LN, LFTP_API_ACTION_FS_LN, LFTP_API_ACTION_FS_CHMOD, LFTP_API_ACTION_FS_CHMOD
   };
   lftp_api_action_t *act = m.Action(kinds[c], sid);
   size_t *count = &act->params.paths.path_count;
   switch(c) {
   case C_MKDIR:
      act->params.paths.paths = m.List("new", 0, count);
      break;
   case C_MKDIR_P:
      act->params.paths.paths = m.List("p/q", 0, count);
      act->params.paths.parents = 1;
      break;
   case C_RMDIR:
      act->params.paths.paths = m.List("e", 0, count);
      break;
   case C_RM:
      act->params.rm.paths = m.List("f1", "f2", &act->params.rm.path_count);
      break;
   case C_RM_R:
      act->params.rm.paths = m.List("d", 0, &act->params.rm.path_count);
      act->params.rm.recursive = 1;
      break;
   case C_MRM:
      act->params.rm.paths = m.List("*.o", 0, &act->params.rm.path_count);
      act->params.rm.patterns = 1;
      break;
   case C_MV:
      act->params.mv.from = m.Str("f1");
      act->params.mv.to = m.Str("moved");
      break;
   case C_MMV:
      act->params.mmv.patterns = m.List("*.o", 0, &act->params.mmv.pattern_count);
      act->params.mmv.dest_dir = m.Str("d");
      break;
   case C_LN_S:
   case C_LN:
      act->params.ln.target = m.Str("f1");
      act->params.ln.link_path = m.Str("l");
      act->params.ln.symbolic = c == C_LN_S;
      break;
   case C_CHMOD:
      act->params.chmod.paths = m.List("f1", 0, &act->params.chmod.path_count);
      act->params.chmod.mode = m.Str("640");
      break;
   case C_CHMOD_R:
      act->params.chmod.paths = m.List("d", 0, &act->params.chmod.path_count);
      act->params.chmod.mode = m.Str("711");
      act->params.chmod.recursive = 1;
      break;
   case C_END:
      CHECK(false);
   }
   return act;
}

// The effect of a case in the directory it was made for.
static bool case_done(fs_case_t c, const xstring &dir)
{
   switch(c) {
   case C_MKDIR:
      return S_ISDIR(mode_at(dir, "new"));
   case C_MKDIR_P:
      return S_ISDIR(mode_at(dir, "p/q"));
   case C_RMDIR:
      return !exists(dir, "e") && exists(dir, "d");
   case C_RM:
      return !exists(dir, "f1") && !exists(dir, "f2") && exists(dir, "x.o");
   case C_RM_R:
      return !exists(dir, "d") && exists(dir, "e");
   case C_MRM:
      return !exists(dir, "x.o") && !exists(dir, "y.o") && exists(dir, "f1");
   case C_MV:
      return !exists(dir, "f1") && exists(dir, "moved");
   case C_MMV:
      return !exists(dir, "x.o") && exists(dir, "d/x.o") && exists(dir, "d/y.o");
   case C_LN_S:
      return S_ISLNK(mode_at(dir, "l"));
   case C_LN:
      return S_ISREG(mode_at(dir, "l"));
   case C_CHMOD:
      return (mode_at(dir, "f1") & 07777) == 0640;
   case C_CHMOD_R:
      return (mode_at(dir, "d") & 07777) == 0711 && (mode_at(dir, "d/inner") & 07777) == 0711;
   case C_END:
      break;
   }
   CHECK(false);
   return false;
}

static void test_actions_run_in_the_remembered_directory()
{
   static const char *const labels[C_END] = {
      "mkdir \"new\"", "mkdir -p \"p/q\"", "rmdir \"e\"", "rm \"f1\" \"f2\"", "rm -r \"d\"", "mrm \"*.o\"",
      "mv \"f1\" \"moved\"", "mmv \"*.o\" \"d\"", "ln -s \"f1\" \"l\"", "ln \"f1\" \"l\"", "chmod 640 \"f1\"",
      "chmod -R 711 \"d\""
   };
   for(int i = 0; i < C_END; i++) {
      const fs_case_t c = static_cast<fs_case_t>(i);
      ActionFx f;
      CallerMemory m;
      lftp_api_action_t *a = build_case(c, m, f.sid);
      const lftp_api_action_kind_t kind = a->kind;
      Ref<ApiAction> act;
      ApiStatus st = ApiAction::Create(a, f.fs, f.sessions, &act);
      expect_same(st, ApiStatus::Ok(), labels[i]);
      m.Destroy();
      CHECK(act.get() != 0);
      CHECK(f.Operations() == 0 && !case_done(c, f.a));
      CHECK(act->Kind() == kind);
      CHECK(!strcmp(act->SessionId(), f.sid));
      CHECK(!strcmp(act->Label(), labels[i]));
      CHECK(act->SleepMs() == 0);
      f.Cd(f.b);
      for(int round = 0; round < 2; round++) {
         if(round)
            f.Rebuild();
         ApiFsOperation op;
         expect_same(act->StartFs(f.fs, &op), ApiStatus::Ok(), labels[i]);
         f.Finish(op.op_id);
         CHECK(case_done(c, f.a));
         CHECK(!case_done(c, f.b));
      }
   }
}

static void test_sleep_action()
{
   ActionFx f;
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_SLEEP;
   const long long max_ms = 365LL * 24 * 60 * 60 * 1000;
   static const struct { long long ms; const char *label; } good[] = {
      { 0, "sleep 0s" }, { 5000, "sleep 5s" }, { 1500, "sleep 1500ms" }, { 1, "sleep 1ms" },
      { 365LL * 24 * 60 * 60 * 1000, "sleep 31536000s" }
   };
   for(size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
      a.params.sleep.duration_ms = good[i].ms;
      a.session_id = i ? "" : 0;
      Ref<ApiAction> act;
      CHECK(ApiAction::Create(&a, f.fs, f.sessions, &act).ok());
      CHECK(act->Kind() == LFTP_API_ACTION_SLEEP && act->SleepMs() == good[i].ms);
      CHECK(!strcmp(act->SessionId(), ""));
      CHECK(!strcmp(act->Label(), good[i].label));
      CHECK(act->ParamBytes() > static_cast<long long>(strlen(good[i].label)));
      ApiFsOperation op;
      expect_error(act->StartFs(f.fs, &op), LFTP_API_ERR_INVALID_ARGUMENT, "kind");
   }
   const long long bad[] = { -1, max_ms + 1 };
   for(int i = 0; i < 2; i++) {
      a.params.sleep.duration_ms = bad[i];
      a.session_id = 0;
      Ref<ApiAction> act;
      expect_error(ApiAction::Create(&a, f.fs, f.sessions, &act), LFTP_API_ERR_INVALID_ARGUMENT, "duration_ms");
      CHECK(act.get() == 0);
   }
   a.params.sleep.duration_ms = 1;
   a.session_id = f.sid;
   Ref<ApiAction> act;
   expect_error(ApiAction::Create(&a, f.fs, f.sessions, &act), LFTP_API_ERR_INVALID_ARGUMENT, "session_id");
   CHECK(act.get() == 0 && f.Operations() == 0);
}

// The same call without an action.
static ApiStatus direct_start(FilesystemService &fs, const lftp_api_action_t &a)
{
   ApiFsOperation out;
   switch(a.kind) {
   case LFTP_API_ACTION_FS_MKDIR:
      return fs.StartMkdir(a.session_id, a.params.paths, &out);
   case LFTP_API_ACTION_FS_RMDIR:
      return fs.StartRmdir(a.session_id, a.params.paths, &out);
   case LFTP_API_ACTION_FS_RM:
      return fs.StartRm(a.session_id, a.params.rm, &out);
   case LFTP_API_ACTION_FS_MV:
      return fs.StartMv(a.session_id, a.params.mv, &out);
   case LFTP_API_ACTION_FS_MMV:
      return fs.StartMmv(a.session_id, a.params.mmv, &out);
   case LFTP_API_ACTION_FS_LN:
      return fs.StartLn(a.session_id, a.params.ln, &out);
   case LFTP_API_ACTION_FS_CHMOD:
      return fs.StartChmod(a.session_id, a.params.chmod, &out);
   case LFTP_API_ACTION_SLEEP:
      break;
   }
   CHECK(false);
   return ApiStatus::Ok();
}

// Refused, with the answer of a direct start, and nothing is left behind.
static void refused(ActionFx &f, const lftp_api_action_t &a, const char *what)
{
   const ApiStatus want = direct_start(f.fs, a);
   CHECK(!want.ok());
   lftp_api_action_t ok;
   memset(&ok, 0, sizeof(ok));
   ok.kind = LFTP_API_ACTION_SLEEP;
   Ref<ApiAction> act;
   CHECK(ApiAction::Create(&ok, f.fs, f.sessions, &act).ok());   // an error must take this away
   expect_same(ApiAction::Create(&a, f.fs, f.sessions, &act), want, what);
   CHECK(act.get() == 0);
   CHECK(f.Operations() == 0);
}

static void test_refusals_equal_a_direct_start()
{
   ActionFx f;
   static const char *many[1001];
   for(int i = 0; i < 1001; i++)
      many[i] = "f1";
   const char *one[] = { "f1" };
   const char *empty[] = { "" };
   const char *null_element[] = { "f1", 0 };
   const char *outside[] = { "/etc/passwd" };
   const char *parent[] = { "../x" };
   const lftp_api_action_kind_t list_kinds[] = {
      LFTP_API_ACTION_FS_MKDIR, LFTP_API_ACTION_FS_RMDIR, LFTP_API_ACTION_FS_RM, LFTP_API_ACTION_FS_MMV,
      LFTP_API_ACTION_FS_CHMOD
   };
   const char *const sids[] = { f.sid.get(), 0, "", "s999" };
   for(size_t k = 0; k < sizeof(list_kinds) / sizeof(list_kinds[0]); k++) {
      for(size_t s = 0; s < sizeof(sids) / sizeof(sids[0]); s++) {
         for(int scan = 0; scan < 2; scan++) {
            static const struct { int which; size_t count; } lists[] = {
               { 0, 2 }, { 1, 0 }, { 2, 1001 }, { 3, 1 }, { 4, 2 }, { 5, 1 }, { 6, 1 }, { 1, 1 }
            };
            for(size_t l = 0; l < sizeof(lists) / sizeof(lists[0]); l++) {
               const char *const *values[] = { 0, one, many, empty, null_element, outside, parent };
               const char *const *paths = values[lists[l].which];
               const size_t count = lists[l].count;
               const bool good = lists[l].which == 1 && count == 1;
               if(good && s == 0)
                  continue;
               lftp_api_action_t a;
               memset(&a, 0, sizeof(a));
               a.kind = list_kinds[k];
               a.session_id = sids[s];
               switch(a.kind) {
               case LFTP_API_ACTION_FS_RM:
                  a.params.rm.paths = paths;
                  a.params.rm.path_count = count;
                  a.params.rm.recursive = scan;
                  break;
               case LFTP_API_ACTION_FS_MMV:
                  a.params.mmv.patterns = paths;
                  a.params.mmv.pattern_count = count;
                  a.params.mmv.dest_dir = "d";
                  break;
               case LFTP_API_ACTION_FS_CHMOD:
                  a.params.chmod.paths = paths;
                  a.params.chmod.path_count = count;
                  a.params.chmod.mode = "644";
                  a.params.chmod.recursive = scan;
                  break;
               default:
                  a.params.paths.paths = paths;
                  a.params.paths.path_count = count;
                  break;
               }
               // mkdir of "../x" and of a path outside are refusals too; rm of a missing name is not.
               char what[80];
               (void)snprintf(what, sizeof(what), "kind %d session %d list %d scan %d", static_cast<int>(a.kind),
                              static_cast<int>(s), static_cast<int>(l), scan);
               refused(f, a, what);
            }
         }
      }
   }
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.session_id = f.sid;
   a.kind = LFTP_API_ACTION_FS_CHMOD;
   a.params.chmod.paths = one;
   a.params.chmod.path_count = 1;
   static const char *const modes[] = { 0, "", "nonsense", "u+s", "4755" };
   for(size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
      a.params.chmod.mode = modes[i];
      refused(f, a, "mode");
   }
   a.params.chmod.mode = "644";
   a.params.chmod.limits.timeout_ms = -1;
   refused(f, a, "chmod timeout");
   a.params.chmod.limits.timeout_ms = 0;
   a.params.chmod.limits.max_entries = -1;
   refused(f, a, "chmod max_entries");

   memset(&a.params, 0, sizeof(a.params));
   a.kind = LFTP_API_ACTION_FS_MV;
   static const char *const pairs[][2] = {
      { 0, "x" }, { "f1", 0 }, { "", "x" }, { "f1", "" }, { "/etc/passwd", "x" }, { "f1", "/etc/x" }, { ".", "x" },
      { "f1", "bm:x" }
   };
   for(size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
      a.params.mv.from = pairs[i][0];
      a.params.mv.to = pairs[i][1];
      refused(f, a, "mv");
   }
   a.params.mv.from = "f1";
   a.params.mv.to = "x";
   a.params.mv.timeout_ms = -1;
   refused(f, a, "mv timeout");

   memset(&a.params, 0, sizeof(a.params));
   a.kind = LFTP_API_ACTION_FS_LN;
   static const char *const links[][2] = {
      { 0, "l" }, { "f1", 0 }, { "", "l" }, { "f1", "" }, { "/etc/passwd", "l" }, { "../x", "l" }, { "f1", "/etc/l" }
   };
   for(size_t i = 0; i < sizeof(links) / sizeof(links[0]); i++) {
      a.params.ln.target = links[i][0];
      a.params.ln.link_path = links[i][1];
      a.params.ln.symbolic = 1;
      refused(f, a, "ln");
   }
   a.params.ln.target = "f1";
   a.params.ln.link_path = "l";
   a.params.ln.timeout_ms = -1;
   refused(f, a, "ln timeout");

   memset(&a.params, 0, sizeof(a.params));
   a.kind = LFTP_API_ACTION_FS_MMV;
   a.params.mmv.patterns = one;
   a.params.mmv.pattern_count = 1;
   static const char *const dests[] = { 0, "", "/etc", "file:x" };
   for(size_t i = 0; i < sizeof(dests) / sizeof(dests[0]); i++) {
      a.params.mmv.dest_dir = dests[i];
      refused(f, a, "mmv dest");
   }

   // what only an action can get wrong
   Ref<ApiAction> act;
   expect_error(ApiAction::Create(0, f.fs, f.sessions, &act), LFTP_API_ERR_INVALID_ARGUMENT, "action");
   memset(&a, 0, sizeof(a));
   a.session_id = f.sid;
   expect_error(ApiAction::Create(&a, f.fs, f.sessions, &act), LFTP_API_ERR_INVALID_ARGUMENT, "kind");
   const int unknown[] = { 9, 99, -1 };
   for(int i = 0; i < 3; i++) {
      CHECK(sizeof(a.kind) == sizeof(int));
      memcpy(&a.kind, &unknown[i], sizeof(int));
      expect_error(ApiAction::Create(&a, f.fs, f.sessions, &act), LFTP_API_ERR_INVALID_ARGUMENT, "kind");
      CHECK(act.get() == 0);
   }
   a.kind = LFTP_API_ACTION_SLEEP;
   a.session_id = 0;
   expect_error(ApiAction::Create(&a, f.fs, f.sessions, 0), LFTP_API_ERR_INVALID_ARGUMENT, "out");
}

// A session on a server that is never reached: nothing here steps the scheduler.
static void open_ftp(ActionFx &f, const char *password, bool verify, xstring &sid)
{
   ApiSessionOpenParams p;
   p.url_or_host.set("127.0.0.1");
   p.proto.set("ftp");
   p.port.set("1");
   p.user.set("alice");
   p.password.set(password);
   p.has_password = true;
   p.verify = verify;
   ApiSessionInfo info;
   CHECK(f.sessions.OpenSession(p, &info).ok());
   sid.set(S(info.session_id));
}

static void test_verifying_session()
{
   ActionFx f;
   xstring sid;
   open_ftp(f, "pw", true, sid);
   const char *one[] = { "f1" };
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_RM;
   a.session_id = sid;
   a.params.rm.paths = one;
   a.params.rm.path_count = 1;
   refused(f, a, "verifying");
   Ref<ApiAction> act;
   expect_error(ApiAction::Create(&a, f.fs, f.sessions, &act), LFTP_API_ERR_CONFLICT, "session_id");
   a.params.rm.paths = 0;
   refused(f, a, "verifying, null paths");
}

static void test_start_checks_again()
{
   const char *one[] = { "f1" };
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_RM;
   a.params.rm.paths = one;
   a.params.rm.path_count = 1;
   {
      // the directory was swapped for a link
      ActionFx f;
      a.session_id = f.sid;
      Ref<ApiAction> act;
      CHECK(ApiAction::Create(&a, f.fs, f.sessions, &act).ok());
      xstring moved;
      join_path(moved, f.root, "moved");
      CHECK(rename(f.a, moved) == 0);
      CHECK(symlink("b", f.a) == 0);
      ApiFsOperation op;
      expect_error(act->StartFs(f.fs, &op), LFTP_API_ERR_POLICY_DENIED, "cwd");
      CHECK(exists(f.b, "f1") && exists(moved, "f1") && f.Operations() == 0);
   }
   {
      // the policy no longer allows the directory
      ActionFx f;
      a.session_id = f.sid;
      Ref<ApiAction> act;
      CHECK(ApiAction::Create(&a, f.fs, f.sessions, &act).ok());
      CHECK(f.policy.ClearAllowedLocalDirs().ok());
      CHECK(f.policy.AddAllowedLocalDir(f.b).ok());
      ApiFsOperation op;
      CHECK(act->StartFs(f.fs, &op).code == LFTP_API_ERR_POLICY_DENIED);
      CHECK(exists(f.a, "f1") && f.Operations() == 0);
   }
   {
      // the session is gone
      ActionFx f;
      a.session_id = f.sid;
      Ref<ApiAction> act;
      CHECK(ApiAction::Create(&a, f.fs, f.sessions, &act).ok());
      CHECK(f.sessions.CloseSession(f.sid, true).ok());
      ApiFsOperation op;
      expect_error(act->StartFs(f.fs, &op), LFTP_API_ERR_NOT_FOUND, "session_id");
      CHECK(exists(f.a, "f1") && f.Operations() == 0);
   }
}

static void label_of(ActionFx &f, const lftp_api_action_t &a, xstring &out)
{
   Ref<ApiAction> act;
   const ApiStatus st = ApiAction::Create(&a, f.fs, f.sessions, &act);
   expect_same(st, ApiStatus::Ok(), "label");
   out.set(act->Label());
}

static void rm_action(lftp_api_action_t &a, const char *sid, const char *const *paths, size_t count)
{
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_RM;
   a.session_id = sid;
   a.params.rm.paths = paths;
   a.params.rm.path_count = count;
}

static void rm_label(ActionFx &f, const char *sid, const char *operand, xstring &out)
{
   const char *one[] = { operand };
   lftp_api_action_t a;
   rm_action(a, sid, one, 1);
   label_of(f, a, out);
}

static void expect_text(const xstring &got, const char *want)
{
   if(strcmp(got, want) != 0) {
      (void)fprintf(stderr, "label [%s], wanted [%s]\n", got.get(), want);
      exit(1);
   }
}

static void append_times(xstring &s, const char *piece, int times)
{
   for(int i = 0; i < times; i++)
      s.append(piece);
}

static void test_label_forms_and_escapes()
{
   ActionFx f;
   xstring got;
   static const char *many[1000];
   for(int i = 0; i < 1000; i++)
      many[i] = i == 0 ? "a" : i == 1 ? "b" : "c";
   lftp_api_action_t a;
   rm_action(a, f.sid, many, 1000);
   label_of(f, a, got);
   expect_text(got, "rm \"a\" \"b\" (+998 more)");
   rm_action(a, f.sid, many, 3);
   a.params.rm.patterns = 1;
   a.params.rm.recursive = 1;
   label_of(f, a, got);
   expect_text(got, "mrm -r \"a\" \"b\" (+1 more)");

   memset(&a.params, 0, sizeof(a.params));
   a.kind = LFTP_API_ACTION_FS_MMV;
   a.params.mmv.patterns = many;
   a.params.mmv.pattern_count = 4;
   a.params.mmv.dest_dir = "dir";
   label_of(f, a, got);
   expect_text(got, "mmv \"a\" \"b\" (+2 more) \"dir\"");

   static const struct { const char *operand, *label; } escapes[] = {
      { "old", "rm \"old\"" },
      { "a\" \"b", "rm \"a\\\" \\\"b\"" },
      { "c\\d", "rm \"c\\\\d\"" },
      { "a\nb\x1b[31m\x7f\r\t", "rm \"a\\x0ab\\x1b[31m\\x7f\\x0d\\x09\"" },
      { "\xc3\xa9 \xe4\xb8\xad \xf0\x9f\x98\x80", "rm \"\xc3\xa9 \xe4\xb8\xad \xf0\x9f\x98\x80\"" },
      { "\xc2\x80\xc2\x85\xc2\x9f", "rm \"\\u{0080}\\u{0085}\\u{009f}\"" },
      { "a\xe2\x80\xae" "b", "rm \"a\\u{202e}b\"" },
      { "\xe2\x80\x8b\xe2\x80\x8f\xe2\x80\xa8\xe2\x81\xa6\xef\xbb\xbf",
        "rm \"\\u{200b}\\u{200f}\\u{2028}\\u{2066}\\u{feff}\"" },
      { "\xc2\xad\xd8\x9c\xf3\xa0\x81\x81", "rm \"\\u{00ad}\\u{061c}\\u{e0041}\"" },
      { "\xff\x85\xc0\xaf", "rm \"\\xff\\x85\\xc0\\xaf\"" },
      { "\xed\xa0\x80", "rm \"\\xed\\xa0\\x80\"" },
      { "\xe0\x80\xaf\xf4\x90\x80\x80", "rm \"\\xe0\\x80\\xaf\\xf4\\x90\\x80\\x80\"" },
      { "\xe2\x80", "rm \"\\xe2\\x80\"" },
      // no URL: nothing is masked, and nothing comes out encoded
      { "a b@c", "rm \"a b@c\"" },
      { "x:y@z", "rm \"x:y@z\"" },
      { "u:pw @h", "rm \"u:pw @h\"" },
      { "a%20b 100% #?&+", "rm \"a%20b 100% #?&+\"" },
      { "d/ftp://h:21/a b@c", "rm \"d/ftp://h:21/a b@c\"" },
      // an operand is one token: a break does not end the URL in it
      { "d/ftp://bob:my pw@h/p", "rm \"d/ftp://bob:***@h/p\"" },
      { "d/ftp://bob:my\npw@h/p", "rm \"d/ftp://bob:***@h/p\"" },
      { "d/ftp://bob:12 34@h/p", "rm \"d/ftp://bob:***@h/p\"" },
      { "d/ftp://bob:a\tb\x7f" "c@h/p q", "rm \"d/ftp://bob:***@h/p q\"" },
      { "d/ftp://bob:my pw/x@h/p", "rm \"d/ftp://bob:***@h/p\"" }
   };
   for(size_t i = 0; i < sizeof(escapes) / sizeof(escapes[0]); i++) {
      rm_label(f, f.sid, escapes[i].operand, got);
      expect_text(got, escapes[i].label);
   }

   // The cut: 256 bytes with "...", never inside a character or an escape.
   static const struct { const char *piece, *shown, *tail; int times, kept; } cuts[] = {
      { "a", "a", "\"", 251, 251 },          // exactly 256
      { "a", "a", "...", 252, 249 },
      { "a/", "a/", "a...", 1000, 124 },
      { "\xc3\xa9", "\xc3\xa9", "...", 126, 124 },
      { "\x01", "\\x01", "...", 100, 62 },
      { "\"", "\\\"", "...", 200, 124 },
      { "\xe2\x80\xae", "\\u{202e}", "...", 40, 31 }
   };
   for(size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); i++) {
      xstring operand, want;
      append_times(operand, cuts[i].piece, cuts[i].times);
      want.set("rm \"");
      append_times(want, cuts[i].shown, cuts[i].kept);
      want.append(cuts[i].tail);
      CHECK(want.length() <= 256);
      rm_label(f, f.sid, operand, got);
      expect_text(got, want);
   }
}

// No label of this session may hold a part of its password.
static void test_labels_hold_no_password()
{
   ActionFx f;
   const char *password = "Zq{9}sentinel";
   xstring sid;
   open_ftp(f, password, false, sid);
   xstring got;
   static const struct { const char *operand, *label; } cases[] = {
      { "Zq{9}sentinel", "rm \"***\"" },
      { "x-Zq{9}sentinel-y", "rm \"x-***-y\"" },
      { "Zq%7B9%7Dsentinel", "rm \"***\"" },
      { "d/ftp://alice:Zq{9}sentinel@h/p", "rm \"d/ftp://alice:***@h/p\"" },
      { "d/ftp://alice:Zq%7B9%7Dsentinel@h/p", "rm \"d/ftp://alice:***@h/p\"" },
      { "d/ftp://bob:otherpw@h/p", "rm \"d/ftp://bob:***@h/p\"" },
      { "d/ftp://bob:other pw@h/p", "rm \"d/ftp://bob:***@h/p\"" },
      { "d/ftp://alice:Zq{9}sentinel@h/p a", "rm \"d/ftp://alice:***@h/p a\"" }
   };
   for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      rm_label(f, sid, cases[i].operand, got);
      expect_text(got, cases[i].label);
   }
   // across the cut: the password is masked before the label is cut
   for(int n = 230; n < 262; n++) {
      xstring operand;
      append_times(operand, "a", n);
      operand.append(password);
      rm_label(f, sid, operand, got);
      CHECK(got.length() <= 256);
      CHECK(!strstr(got, "Zq") && !strstr(got, "sentinel"));
   }
   // every operand of every kind
   const char *pw_list[] = { "Zq{9}sentinel", "d/Zq{9}sentinel" };
   for(int c = 0; c < C_END; c++) {
      CallerMemory m;
      lftp_api_action_t *a = build_case(static_cast<fs_case_t>(c), m, sid);
      lftp_api_action_t x = *a;
      switch(x.kind) {
      case LFTP_API_ACTION_FS_MV:
         x.params.mv.from = pw_list[0];
         x.params.mv.to = pw_list[1];
         break;
      case LFTP_API_ACTION_FS_MMV:
         x.params.mmv.patterns = pw_list;
         x.params.mmv.pattern_count = 2;
         x.params.mmv.dest_dir = password;
         break;
      case LFTP_API_ACTION_FS_LN:
         x.params.ln.target = pw_list[0];
         x.params.ln.link_path = pw_list[1];
         break;
      case LFTP_API_ACTION_FS_RM:
         x.params.rm.paths = pw_list;
         x.params.rm.path_count = 2;
         break;
      case LFTP_API_ACTION_FS_CHMOD:
         x.params.chmod.paths = pw_list;
         x.params.chmod.path_count = 2;
         break;
      default:
         x.params.paths.paths = pw_list;
         x.params.paths.path_count = 2;
         break;
      }
      label_of(f, x, got);
      CHECK(strstr(got, "***") && !strstr(got, "Zq") && !strstr(got, "sentinel"));
   }
   // The password is looked for in the text as it is, not as it is shown: this one
   // is written differently when escaped.
   const char *odd = "Zq\"9\\se\xe2\x80\xae" "nt";
   xstring odd_sid;
   open_ftp(f, odd, false, odd_sid);
   xstring in_url;
   in_url.vset("d/ftp://alice:", odd, "@h/p", NULL);
   xstring inside;
   inside.vset("x-", odd, "-y", NULL);
   const struct { const char *operand, *label; } odd_cases[] = {
      { odd, "rm \"***\"" },
      { inside, "rm \"x-***-y\"" },
      { in_url, "rm \"d/ftp://alice:***@h/p\"" },
      { "Zq%229%5Cse%E2%80%AEnt", "rm \"***\"" }
   };
   for(size_t i = 0; i < sizeof(odd_cases) / sizeof(odd_cases[0]); i++) {
      rm_label(f, odd_sid, odd_cases[i].operand, got);
      expect_text(got, odd_cases[i].label);
   }
   // a password with URL delimiters can hide a URL: the whole operand goes
   xstring other;
   open_ftp(f, "a:b/c@d", false, other);
   rm_label(f, other, "x-a:b/c@d", got);
   expect_text(got, "rm \"***\"");
}

// A label for more than two operands ends with the whole count, however long the
// operands before it are.
static void test_label_count_is_whole()
{
   ActionFx f;
   xstring sid;   // remote: a name of any length is not looked up on the disk
   open_ftp(f, "pw", false, sid);
   static const char *many[1000];
   for(int i = 0; i < 1000; i++)
      many[i] = "b";
   lftp_api_action_t a;
   xstring got;
   for(int n = 200; n < 300; n++) {
      xstring first, body, want;
      append_times(first, "a", n);
      many[0] = first;
      rm_action(a, sid, many, 1000);
      label_of(f, a, got);
      body.vset("rm \"", first.get(), "\" \"b\"", NULL);
      want.set(body);
      if(body.length() + strlen(" (+998 more)") > 256) {
         want.truncate(256 - 3 - strlen(" (+998 more)"));
         want.append("...");
      }
      want.append(" (+998 more)");
      CHECK(want.length() <= 256);
      expect_text(got, want);
   }
   // what follows the count is cut before the count is
   xstring dest, want;
   append_times(dest, "d", 300);
   many[0] = "a";
   memset(&a.params, 0, sizeof(a.params));
   a.kind = LFTP_API_ACTION_FS_MMV;
   a.params.mmv.patterns = many;
   a.params.mmv.pattern_count = 4;
   a.params.mmv.dest_dir = dest;
   label_of(f, a, got);
   want.set("mmv \"a\" \"b\" \"");
   append_times(want, "d", 256 - 3 - static_cast<int>(strlen(" (+2 more)")) - static_cast<int>(want.length()));
   want.append("... (+2 more)");
   CHECK(want.length() == 256);
   expect_text(got, want);
   // and a long mode, which comes before the operands
   xstring mode;
   mode.set("u+");
   append_times(mode, "x", 1000);
   memset(&a.params, 0, sizeof(a.params));
   a.kind = LFTP_API_ACTION_FS_CHMOD;
   a.params.chmod.paths = many;
   a.params.chmod.path_count = 3;
   a.params.chmod.mode = mode;
   label_of(f, a, got);
   CHECK(got.length() == 256);
   CHECK(!strcmp(got.get() + got.length() - strlen("x... (+1 more)"), "x... (+1 more)"));
}

// A mode is compiled with an allocation for every operator and is part of the
// label, where the password is looked for: its length is limited.
static void test_mode_limit()
{
   ActionFx f;
   xstring ftp;
   open_ftp(f, "x", false, ftp);
   const char *one[] = { "f1" };
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_CHMOD;
   a.params.chmod.paths = one;
   a.params.chmod.path_count = 1;
   xstring mode;
   mode.set("u+");
   mode.append_padding((1 << 20) - 2, 'x');
   const char *const sids[] = { ftp.get(), f.sid.get() };
   const size_t too_long[] = { mode.length(), 4097 };
   for(int l = 0; l < 2; l++) {
      mode.truncate(too_long[l]);
      a.params.chmod.mode = mode;
      for(int s = 0; s < 2; s++) {
         for(int recursive = 0; recursive < 2; recursive++) {
            a.session_id = sids[s];
            a.params.chmod.recursive = recursive;
            const ApiStatus st = direct_start(f.fs, a);
            expect_error(st, LFTP_API_ERR_INVALID_ARGUMENT, "mode");
            CHECK(!strcmp(st.message, "mode is longer than 4096 bytes"));
            refused(f, a, "long mode");
         }
      }
   }
   // at the limit only the syntax counts
   mode.truncate(4096);
   a.params.chmod.mode = mode;
   a.params.chmod.recursive = 0;
   xstring got;
   for(int s = 0; s < 2; s++) {
      a.session_id = sids[s];
      label_of(f, a, got);
      CHECK(!strncmp(got, "chmod u+", 8) && got.length() <= 256);
   }
   xstring bad;
   append_times(bad, "z", 4096);
   a.params.chmod.mode = bad;
   refused(f, a, "bad mode of 4096 bytes");
   expect_error(direct_start(f.fs, a), LFTP_API_ERR_INVALID_ARGUMENT, "mode");
}

static long long param_bytes(ActionFx &f, const lftp_api_action_t &a)
{
   Ref<ApiAction> act;
   expect_same(ApiAction::Create(&a, f.fs, f.sessions, &act), ApiStatus::Ok(), "param_bytes");
   return act->ParamBytes();
}

static void test_param_bytes_and_cap()
{
   ActionFx f;
   const char *paths[] = { "f1", "f2", "a-longer-operand", "x" };
   lftp_api_action_t a;
   rm_action(a, f.sid, paths, 3);
   const long long three = param_bytes(f, a);
   // at least the strings with their terminators, the pointers and the remembered path
   CHECK(three > static_cast<long long>(3 + 3 + 17 + 3 * sizeof(char *) + f.a.length() + 1));
   a.params.rm.path_count = 4;
   CHECK(param_bytes(f, a) == three + 2 + static_cast<long long>(sizeof(char *)));
   const char *longer[] = { "f1", "f2", "a-longer-operand-and-more" };
   rm_action(a, f.sid, longer, 3);
   CHECK(param_bytes(f, a) == three + 9);

   // Every operand is limited, the directory that a remote session is in is not:
   // there an action can be too large.
   const long long cap = 16LL * 1024 * 1024;
   xstring sid;
   open_ftp(f, "pw", false, sid);
   xstring dir;
   dir.set("/");
   dir.append_padding(static_cast<int>(cap) - 3000, 'a');   // one allocation
   ApiSessionInfo info;
   CHECK(f.sessions.ChangeRemoteDir(sid, dir, false, &info).ok());
   xstring operand;
   append_times(operand, "b", 500);   // long enough for a label of the full length
   const char *one[] = { operand.get() };
   // mkdir: rm also takes the directory apart, which for one of this size is
   // slow under the sanitizers
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_MKDIR;
   a.session_id = sid;
   a.params.paths.paths = one;
   a.params.paths.path_count = 1;
   const long long more = cap - param_bytes(f, a);
   CHECK(more > 0 && more < 4096 - 500);
   append_times(operand, "b", static_cast<int>(more));
   one[0] = operand;
   CHECK(param_bytes(f, a) == cap);
   operand.append('b');
   one[0] = operand;
   Ref<ApiAction> act;
   expect_error(ApiAction::Create(&a, f.fs, f.sessions, &act), LFTP_API_ERR_PAYLOAD_TOO_LARGE, "params");
   CHECK(act.get() == 0 && f.Operations() == 0);
}

int main(int argc, char **argv)
{
   static char fallback_prog[] = "api-jobs";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   FileAccess::ClassInit();
   // Never touch ~/.local/share/lftp/bookmarks from unit tests.
   CHECK(ResMgr::Set("bmk:auto-sync", 0, "no") == 0);
   test_order_and_copies();
   test_masks_counts_and_errors();
   test_eviction_and_disable();
   test_bytes_and_cuts();
   test_progress();
   test_lost_bound();
   test_random_against_model();
   test_actions_run_in_the_remembered_directory();
   test_sleep_action();
   test_refusals_equal_a_direct_start();
   test_verifying_session();
   test_start_checks_again();
   test_label_forms_and_escapes();
   test_labels_hold_no_password();
   test_label_count_is_whole();
   test_mode_limit();
   test_param_bytes_and_cap();
   return 0;
}
