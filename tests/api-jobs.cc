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
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "lftp/api.h"
#include "api/ApiAction.h"
#include "api/ApiClock.h"
#include "api/ApiContext.h"
#include "api/ApiEventBus.h"
#include "api/ApiObservers.h"
#include "api/ApiSchedule.h"
#include "api/ApiPolicy.h"
#include "api/BookmarkAliasCacheService.h"
#include "api/FilesystemService.h"
#include "api/JobQueueService.h"
#include "api/SessionSlotService.h"
#include "FileAccess.h"
#include "Ref.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "Timer.h"
#include "xarray.h"
#include "xstring.h"
#include "api-mock-ftp.h"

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
   const long long one = sizeof(ApiEvent) + 3 + 1001;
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

   // the job's type is stored, copied and counted
   ApiEventBus typed;
   CHECK(typed.Enable(API_EVENT_ALL).ok());
   ApiEvent e;
   e.type = API_EVENT_JOB_CREATED;
   e.subject_id.set("j");
   e.text.set("label");
   e.job_type.set("fs.mkdir");
   ApiEvent assigned;
   assigned = ApiEvent(e);
   typed.Publish(assigned);
   CHECK(typed.BytesInUse() == static_cast<long long>(sizeof(ApiEvent)) + 2 + 6 + 9);
   ReadResult t(typed, 0);
   CHECK(t.ev.count() == 1 && t.ev[0]->job_type.eq("fs.mkdir") && t.ev[0]->text.eq("label"));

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

// One setting.changed per name, as one progress per job: the last change, with a new
// number. It pushes nothing else out.
static void test_one_setting_event_per_name()
{
   ApiEventBus bus(4);
   CHECK(bus.Enable(API_EVENT_ALL).ok());
   publish(bus, API_EVENT_JOB_COMPLETED, "job-1");             // 1
   publish(bus, API_EVENT_SETTING_CHANGED, "http:cookie");     // 2
   publish(bus, API_EVENT_SETTING_CHANGED, "net:timeout");     // 3
   publish(bus, API_EVENT_JOB_PROGRESS, "http:cookie");        // 4: another kind, the same text
   for(int i = 0; i < 100; i++)
      publish(bus, API_EVENT_SETTING_CHANGED, "http:cookie");  // 5 to 104
   CHECK(bus.Count() == 4);
   {
      ReadResult r(bus, 0);
      CHECK(r.code == LFTP_API_OK && r.lost == 0 && r.next == 104 && r.ev.count() == 4);
      CHECK(r.ev[0]->seq == 1 && r.ev[1]->seq == 3 && r.ev[2]->seq == 4 && r.ev[3]->seq == 104);
      CHECK(r.ev[3]->type == API_EVENT_SETTING_CHANGED && r.ev[3]->subject_id.eq("http:cookie"));
      CHECK(r.ev[2]->type == API_EVENT_JOB_PROGRESS);
   }
   // "anything may have changed" is one name too
   publish(bus, API_EVENT_SETTING_CHANGED, "");                // 105: evicts 1
   publish(bus, API_EVENT_SETTING_CHANGED, "");                // 106
   {
      ReadResult r(bus, 0);
      CHECK(r.code == LFTP_API_OK && r.lost == 1 && r.ev.count() == 4 && r.ev[3]->seq == 106);
   }
   // an evicted or dropped one is not replaced any more
   publish(bus, API_EVENT_SETTING_CHANGED, "a");
   publish(bus, API_EVENT_SETTING_CHANGED, "b");
   publish(bus, API_EVENT_SETTING_CHANGED, "c");
   publish(bus, API_EVENT_SETTING_CHANGED, "d");
   publish(bus, API_EVENT_SETTING_CHANGED, "net:timeout");
   CHECK(bus.Count() == 4);
   bus.Disable();
   CHECK(bus.Enable(API_EVENT_ALL).ok() && bus.Count() == 0);
   publish(bus, API_EVENT_SETTING_CHANGED, "d");
   publish(bus, API_EVENT_SETTING_CHANGED, "d");
   CHECK(bus.Count() == 1);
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
         const int kind = rnd() % 5;
         m.type = kind < 4 ? 1 << kind : API_EVENT_SETTING_CHANGED;
         m.subject = rnd() % 4;
         const int len = rnd() % 150;
         memset(text, 't', len);
         text[len] = 0;
         publish(bus, (ApiEventType)m.type, ids[m.subject], text);
         if(!(mask & m.type))
            continue;
         m.seq = ++seq;
         m.bytes = static_cast<long long>(sizeof(ApiEvent)) + m.subject + 2 + len + 1 + 1;
         const bool one_per_subject = m.type == API_EVENT_JOB_PROGRESS || m.type == API_EVENT_SETTING_CHANGED;
         for(int i = 0; i < n && one_per_subject; i++) {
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
      CHECK(fs.ReleaseOwnedOperation(op_id).ok());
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
      { "a/", "a/", "a...", 200, 124 },   // a local path has 256 components at most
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
   // No session call takes a path that long. The directory is set on the object,
   // as if a server had named it.
   FileAccess *fa = 0;
   CHECK(f.sessions.BorrowSessionFileAccess(sid, &fa).ok());
   fa->SetCwd(FileAccess::Path(dir));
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

// ---- jobs (JobQueueService) ------------------------------------------------

struct FakeClock : ApiClock {
   long long mono, wall;
   FakeClock() : mono(1000000), wall(1700000000000LL) {}
   long long MonotonicMs() const { return mono; }
   long long WallMs() const { return wall; }
};

static bool is_final(lftp_api_job_state_t s)
{
   return s == LFTP_API_JOB_DONE || s == LFTP_API_JOB_FAILED || s == LFTP_API_JOB_CANCELLED;
}

// Static, in turn: see scratch().
static xarray_p<ApiFsItemError> &job_errors()
{
   static xarray_p<ApiFsItemError> pool[4];
   static unsigned used;
   return pool[used++ % 4];
}
static xarray_p<ApiJobInfo> &job_list()
{
   static xarray_p<ApiJobInfo> pool[4];
   static unsigned used;
   return pool[used++ % 4];
}

// The service with an injected clock. It is destroyed before the services of ActionFx.
struct JobFx : ActionFx {
   ApiEventBus events;
   FakeClock clock;
   JobQueueService jobs;
   MockFtpServer *server;        // stepped with the scheduler when set
   unsigned long long cursor;    // of Events()

   explicit JobFx(const JobQueueService::Limits &limits = JobQueueService::Limits())
      : jobs(fs, sessions, events, &clock, limits), server(0), cursor(0)
   {
   }
   void Step()
   {
      if(server)
         server->Step();
      SMTask::Schedule();
      sessions.TickVerifications();
      fs.TickOperations();
      jobs.Tick();
      SMTask::CollectGarbage();
      if(server) {
         server->Step();
         usleep(300);
      }
   }
   void Pump(int n)
   {
      for(int i = 0; i < n; i++)
         Step();
   }
   const ApiJobInfo &Job(const char *id)
   {
      static ApiJobInfo pool[8];
      static unsigned used;
      ApiJobInfo &info = pool[used++ % 8];
      CHECK(jobs.GetJob(id, &info).ok());
      return info;
   }
   lftp_api_job_state_t State(const char *id) { return Job(id).state; }
   const ApiJobInfo &Wait(const char *id)
   {
      for(int i = 0; i < 20000; i++) {
         if(is_final(State(id)))
            return Job(id);
         Step();
      }
      CHECK(!"the job did not end");
      return Job(id);
   }
   void Start(const lftp_api_action_t *action, xstring &id)
   {
      ApiJobInfo info;
      const ApiStatus st = jobs.StartJob(action, &info);
      if(!st.ok())
         (void)fprintf(stderr, "StartJob: %d %s\n", static_cast<int>(st.code), S(st.message));
      CHECK(st.ok());
      id.set(S(info.id));
   }
   void Sleep(long long ms, xstring &id)
   {
      lftp_api_action_t act;
      memset(&act, 0, sizeof(act));
      act.kind = LFTP_API_ACTION_SLEEP;
      act.params.sleep.duration_ms = ms;
      Start(&act, id);
   }
   // rm of up to two operands on session `session` ("" : the file: session in "a").
   void Rm(const char *first, const char *second, xstring &id, const char *session = 0, long timeout_ms = 0)
   {
      const char *paths[] = { first, second };
      lftp_api_action_t act;
      memset(&act, 0, sizeof(act));
      act.kind = LFTP_API_ACTION_FS_RM;
      act.session_id = session ? session : sid.get();
      act.params.rm.paths = paths;
      act.params.rm.path_count = second ? 2 : 1;
      act.params.rm.limits.timeout_ms = timeout_ms;
      Start(&act, id);
   }
   void Rm(const char *first, xstring &id) { Rm(first, 0, id); }
   // Takes all 16 places for running operations with direct listings, which stay
   // RUNNING until a step.
   void Fill(xstring *ids = 0, const char *session = 0)
   {
      lftp_api_fs_list_params_t p;
      memset(&p, 0, sizeof(p));
      p.path = "";
      for(int i = 0; i < 16; i++) {
         ApiFsOperation op;
         const ApiStatus st = fs.StartList(session ? session : sid.get(), p, &op);
         if(st.code == LFTP_API_ERR_RATE_LIMITED)
            break;
         CHECK(st.ok());
         if(ids)
            ids[i].set(S(op.op_id));
      }
   }
   // The events since the last call, as "type id text;".
   const char *Events()
   {
      static xstring out;
      out.set("");
      ReadResult r(events, cursor);
      CHECK(r.code == LFTP_API_OK && r.lost == 0);
      cursor = r.next;
      for(int i = 0; i < r.ev.count(); i++) {
         const ApiEvent &e = *r.ev[i];
         const char *type = e.type == API_EVENT_JOB_CREATED ? "created"
                            : e.type == API_EVENT_JOB_STATE_CHANGED ? "state"
                            : e.type == API_EVENT_JOB_PROGRESS ? "progress"
                            : e.type == API_EVENT_JOB_COMPLETED ? "completed"
                            : e.type == API_EVENT_JOB_FAILED ? "failed" : "?";
         out.appendf("%s %s %s;", type, S(e.subject_id), S(e.text));
      }
      return out;
   }
};

static void expect_events(JobFx &f, const char *want)
{
   const char *got = f.Events();
   if(strcmp(got, want) != 0) {
      (void)fprintf(stderr, "events \"%s\"\nwanted \"%s\"\n", got, want);
      exit(1);
   }
}

static void check_numbers_unknown(const ApiJobInfo &j)
{
   CHECK(j.items_ok == -1 && j.items_failed == -1 && j.bytes_done == -1 && j.bytes_total == -1);
   CHECK(j.rate_bps == -1 && j.eta_sec == -1);
}

static void test_job_kinds_run_to_done()
{
   static const char *const types[C_END] = {
      "fs.mkdir", "fs.mkdir", "fs.rmdir", "fs.rm", "fs.rm", "fs.rm", "fs.mv", "fs.mmv", "fs.ln", "fs.ln",
      "fs.chmod", "fs.chmod"
   };
   JobFx f;
   for(int c = 0; c < C_END; c++) {
      f.Rebuild();
      CallerMemory m;
      lftp_api_action_t *a = build_case(static_cast<fs_case_t>(c), m, f.sid);
      ApiJobInfo info;
      CHECK(f.jobs.StartJob(a, &info).ok());
      m.Destroy();
      xstring id;
      id.setf("job-%d", c + 1);
      CHECK(id.eq(S(info.id)) && !strcmp(S(info.type), types[c]) && info.state == LFTP_API_JOB_RUNNING);
      CHECK(info.kind != 0 && !strcmp(S(info.session_id), f.sid) && *S(info.label) && *S(info.op_id));
      CHECK(!*S(info.parent_id) && !*S(info.queue_id) && !*S(info.schedule_id) && !*S(info.error_message));
      CHECK(info.created_ms == f.clock.wall && info.start_ms == f.clock.wall && info.end_ms == -1);
      CHECK(info.items_ok == 0 && info.items_failed == 0 && info.bytes_done == -1 && info.bytes_total == -1);
      CHECK(info.rate_bps == -1 && info.eta_sec == -1 && info.error_code == LFTP_API_OK);
      f.clock.wall += 10;
      const ApiJobInfo &end = f.Wait(id);
      CHECK(end.state == LFTP_API_JOB_DONE && end.items_ok > 0 && end.items_failed == 0);
      CHECK(end.end_ms == f.clock.wall && end.start_ms == f.clock.wall - 10 && !strcmp(S(end.op_id), S(info.op_id)));
      CHECK(end.error_code == LFTP_API_OK && case_done(static_cast<fs_case_t>(c), f.a) && f.Operations() == 0);
      CHECK(f.jobs.GetJobErrors(id, job_errors()).ok());
   }
}

static void test_failed_job_keeps_its_errors()
{
   JobFx f;
   xstring id;
   f.Rm("nothing", "f1", id);
   const ApiJobInfo &j = f.Wait(id);
   CHECK(j.state == LFTP_API_JOB_FAILED && j.error_code == LFTP_API_ERR_NOT_FOUND && *S(j.error_message));
   CHECK(j.items_ok == 1 && j.items_failed == 1 && !exists(f.a, "f1") && f.Operations() == 0);
   xarray_p<ApiFsItemError> &errors = job_errors();
   CHECK(f.jobs.GetJobErrors(id, errors).ok() && errors.count() == 1);
   CHECK(!strcmp(S(errors[0]->path), "nothing") && errors[0]->code == LFTP_API_ERR_NOT_FOUND);
}

static void test_sleep_job_uses_the_clock()
{
   JobFx f;
   CHECK(f.jobs.NextWaitMs() == -1);
   xstring id, zero;
   f.Sleep(1000, id);
   const ApiJobInfo &j = f.Job(id);
   CHECK(j.state == LFTP_API_JOB_RUNNING && !strcmp(S(j.type), "sleep") && j.kind == LFTP_API_ACTION_SLEEP);
   CHECK(!*S(j.session_id) && !*S(j.op_id) && j.start_ms == f.clock.wall);
   check_numbers_unknown(j);
   CHECK(f.jobs.NextWaitMs() == 1000);
   f.clock.mono += 400;
   f.clock.wall -= 100000;       // a step of the wall clock changes nothing
   f.Step();
   CHECK(f.State(id) == LFTP_API_JOB_RUNNING && f.jobs.NextWaitMs() == 600);
   CHECK(f.jobs.SuspendJob(id).ok() && f.State(id) == LFTP_API_JOB_SUSPENDED && f.jobs.NextWaitMs() == -1);
   f.clock.mono += 100000;
   f.Step();
   CHECK(f.State(id) == LFTP_API_JOB_SUSPENDED);
   CHECK(f.jobs.ResumeJob(id).ok() && f.State(id) == LFTP_API_JOB_RUNNING && f.jobs.NextWaitMs() == 600);
   f.clock.mono += 599;
   f.Step();
   CHECK(f.State(id) == LFTP_API_JOB_RUNNING && f.jobs.NextWaitMs() == 1);
   f.clock.mono += 1;
   f.Step();
   CHECK(f.State(id) == LFTP_API_JOB_DONE && f.jobs.NextWaitMs() == -1);
   check_numbers_unknown(f.Job(id));
   f.Sleep(0, zero);
   CHECK(f.State(zero) == LFTP_API_JOB_DONE);
   CHECK(f.Job(zero).end_ms >= 0);
}

static void test_ids_bounds_and_refusals()
{
   JobFx f;
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   ApiJobInfo info;
   info.id.set("stale");
   expect_error(f.jobs.StartJob(&a, &info), LFTP_API_ERR_INVALID_ARGUMENT, "kind");
   CHECK(!*S(info.id));
   expect_error(f.jobs.StartJob(0, &info), LFTP_API_ERR_INVALID_ARGUMENT, "action");
   a.kind = LFTP_API_ACTION_SLEEP;
   expect_error(f.jobs.StartJob(&a, 0), LFTP_API_ERR_INVALID_ARGUMENT, "out");
   xstring id, second;
   f.Sleep(1000, id);
   f.Sleep(1000, second);
   CHECK(id.eq("job-1") && second.eq("job-2"));

   static const char *const bad[] = { "", 0, "job-3", "job-0", "core-1", "job-1x" };
   for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
      const lftp_api_err_t code = bad[i] && *bad[i] ? LFTP_API_ERR_NOT_FOUND : LFTP_API_ERR_INVALID_ARGUMENT;
      CHECK(f.jobs.GetJob(bad[i], &info).code == code);
      CHECK(f.jobs.KillJob(bad[i]).code == code);
      CHECK(f.jobs.SuspendJob(bad[i]).code == code);
      CHECK(f.jobs.ResumeJob(bad[i]).code == code);
      CHECK(f.jobs.ReleaseJob(bad[i]).code == code);
      CHECK(f.jobs.GetJobErrors(bad[i], job_errors()).code == code);
   }
   expect_error(f.jobs.GetJob(id, 0), LFTP_API_ERR_INVALID_ARGUMENT, "out");

   xarray_p<ApiJobInfo> &list = job_list();
   CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() == 2);
   CHECK(!strcmp(S(list[0]->id), "job-1") && !strcmp(S(list[1]->id), "job-2"));
   CHECK(f.jobs.ListJobs(1, 5, list).ok() && list.count() == 1 && !strcmp(S(list[0]->id), "job-2"));
   CHECK(f.jobs.ListJobs(0, 1, list).ok() && list.count() == 1 && !strcmp(S(list[0]->id), "job-1"));
   CHECK(f.jobs.ListJobs(2, 0, list).ok() && list.count() == 0);
   expect_error(f.jobs.ListJobs(-1, 0, list), LFTP_API_ERR_INVALID_ARGUMENT, "offset");
   expect_error(f.jobs.ListJobs(0, -1, list), LFTP_API_ERR_INVALID_ARGUMENT, "max_count");

   CHECK(f.jobs.SetProgressInterval(249).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(f.jobs.SetProgressInterval(10001).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(f.jobs.SetProgressInterval(250).ok() && f.jobs.SetProgressInterval(10000).ok());
}

static const lftp_api_job_state_t all_states[] = {
   LFTP_API_JOB_WAITING, LFTP_API_JOB_RUNNING, LFTP_API_JOB_SUSPENDED,
   LFTP_API_JOB_DONE, LFTP_API_JOB_FAILED, LFTP_API_JOB_CANCELLED
};

static void job_in_state(JobFx &f, lftp_api_job_state_t state, xstring &id)
{
   switch(state) {
   case LFTP_API_JOB_WAITING:
      f.Fill();
      f.Rm("f1", id);
      break;
   case LFTP_API_JOB_RUNNING:
      f.Rm("f1", id);
      break;
   case LFTP_API_JOB_SUSPENDED:
      f.Rm("f1", id);
      CHECK(f.jobs.SuspendJob(id).ok());
      break;
   case LFTP_API_JOB_DONE:
      f.Rm("f1", id);
      (void)f.Wait(id);
      break;
   case LFTP_API_JOB_FAILED:
      f.Rm("nothing", id);
      (void)f.Wait(id);
      break;
   case LFTP_API_JOB_CANCELLED:
      f.Rm("f1", id);
      CHECK(f.jobs.KillJob(id).ok());
      break;
   }
   CHECK(f.State(id) == state);
}

static void test_kill_suspend_resume_release_in_every_state()
{
   for(size_t s = 0; s < sizeof(all_states) / sizeof(all_states[0]); s++) {
      const lftp_api_job_state_t state = all_states[s];
      {
         JobFx f;
         xstring id;
         job_in_state(f, state, id);
         const ApiStatus st = f.jobs.KillJob(id);
         if(is_final(state)) {
            CHECK(st.code == LFTP_API_ERR_CONFLICT && f.State(id) == state);
         } else {
            CHECK(st.ok() && f.State(id) == LFTP_API_JOB_CANCELLED && f.Job(id).end_ms >= 0);
            CHECK(f.Job(id).error_code == LFTP_API_OK);
            f.Pump(5);
            CHECK(f.State(id) == LFTP_API_JOB_CANCELLED && exists(f.a, "f1"));
         }
      }
      {
         JobFx f;
         xstring id;
         job_in_state(f, state, id);
         const ApiStatus st = f.jobs.SuspendJob(id);
         if(state == LFTP_API_JOB_RUNNING) {
            CHECK(st.ok() && f.State(id) == LFTP_API_JOB_SUSPENDED);
            f.Pump(5);
            CHECK(f.State(id) == LFTP_API_JOB_SUSPENDED && exists(f.a, "f1"));
         } else {
            CHECK(st.code == LFTP_API_ERR_CONFLICT && f.State(id) == state);
         }
      }
      {
         JobFx f;
         xstring id;
         job_in_state(f, state, id);
         const ApiStatus st = f.jobs.ResumeJob(id);
         if(state == LFTP_API_JOB_SUSPENDED) {
            CHECK(st.ok() && f.State(id) == LFTP_API_JOB_RUNNING);
            CHECK(f.Wait(id).state == LFTP_API_JOB_DONE && !exists(f.a, "f1"));
         } else {
            CHECK(st.code == LFTP_API_ERR_CONFLICT && f.State(id) == state);
         }
      }
      {
         JobFx f;
         xstring id;
         job_in_state(f, state, id);
         const ApiStatus st = f.jobs.ReleaseJob(id);
         ApiJobInfo info;
         if(is_final(state)) {
            CHECK(st.ok() && f.jobs.GetJob(id, &info).code == LFTP_API_ERR_NOT_FOUND);
            CHECK(f.jobs.ListJobs(0, 0, job_list()).ok());
         } else {
            CHECK(st.code == LFTP_API_ERR_CONFLICT && f.State(id) == state);
         }
      }
   }
}

static void test_waiting_jobs_run_in_order()
{
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   xstring ops[16], first, second, sleep;
   f.Fill(ops);
   f.Rm("f1", first);
   f.Rm("f2", second);
   f.Sleep(5000, sleep);
   CHECK(f.State(first) == LFTP_API_JOB_WAITING && f.State(second) == LFTP_API_JOB_WAITING);
   CHECK(f.State(sleep) == LFTP_API_JOB_RUNNING);      // takes no operation
   CHECK(f.Job(first).start_ms == -1 && !*S(f.Job(first).op_id));
   check_numbers_unknown(f.Job(first));
   CHECK(f.jobs.NextWaitMs() > 0 && f.jobs.NextWaitMs() <= 100);
   f.jobs.Tick();
   CHECK(f.State(first) == LFTP_API_JOB_WAITING);
   expect_events(f, "created job-1 rm \"f1\";created job-2 rm \"f2\";created job-3 sleep 5s;state job-3 running;");
   CHECK(f.fs.CancelOperation(ops[0]).ok());
   f.jobs.Tick();
   CHECK(f.State(first) == LFTP_API_JOB_RUNNING && f.State(second) == LFTP_API_JOB_WAITING);
   expect_events(f, "state job-1 running;");
   CHECK(f.Wait(first).state == LFTP_API_JOB_DONE && f.Wait(second).state == LFTP_API_JOB_DONE);
   CHECK(!exists(f.a, "f1") && !exists(f.a, "f2"));
   expect_events(f, "state job-1 done;completed job-1 ;state job-2 running;state job-2 done;completed job-2 ;");

   // resume needs a place, a suspended job holds none
   xstring third, ids[16];
   f.Rm("x.o", third);
   CHECK(f.jobs.SuspendJob(third).ok());
   f.Fill(ids);
   expect_error(f.jobs.ResumeJob(third), LFTP_API_ERR_RATE_LIMITED, "op_id");
   CHECK(f.State(third) == LFTP_API_JOB_SUSPENDED);
}

static void test_a_new_job_does_not_overtake_waiting_ones()
{
   JobFx f;
   xstring ops[16], first, second, sleep;
   f.Fill(ops);
   f.Rm("f1", first);
   CHECK(f.fs.CancelOperation(ops[0]).ok());      // a place is free before the next step
   f.Rm("f2", second);
   f.Sleep(5000, sleep);
   CHECK(f.State(first) == LFTP_API_JOB_WAITING && f.State(second) == LFTP_API_JOB_WAITING);
   CHECK(f.State(sleep) == LFTP_API_JOB_RUNNING);      // needs no operation
   f.jobs.Tick();
   CHECK(f.State(first) == LFTP_API_JOB_RUNNING && f.State(second) == LFTP_API_JOB_WAITING);
   CHECK(f.Wait(first).state == LFTP_API_JOB_DONE && f.Wait(second).state == LFTP_API_JOB_DONE);
}

static void test_active_job_limit()
{
   JobFx f;
   xstring id, first;
   for(int i = 0; i < 256; i++) {
      f.Sleep(100000, id);
      if(i == 0)
         first.set(id);
   }
   // suspended ones count
   CHECK(f.jobs.SuspendJob(first).ok());
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_SLEEP;
   ApiJobInfo info;
   CHECK(f.jobs.StartJob(&a, &info).code == LFTP_API_ERR_RATE_LIMITED && !*S(info.id));
   CHECK(f.jobs.KillJob(first).ok());
   CHECK(f.jobs.StartJob(&a, &info).ok() && !strcmp(S(info.id), "job-257"));
}

static void test_parameter_budget()
{
   ActionFx probe;
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_SLEEP;
   a.params.sleep.duration_ms = 1000;
   Ref<ApiAction> act;
   CHECK(ApiAction::Create(&a, probe.fs, probe.sessions, &act).ok());
   JobQueueService::Limits limits;
   limits.param_bytes = 2 * act->ParamBytes();
   JobFx f(limits);
   xstring one, two, three;
   f.Sleep(1000, one);
   f.Sleep(1000, two);
   ApiJobInfo info;
   expect_error(f.jobs.StartJob(&a, &info), LFTP_API_ERR_PAYLOAD_TOO_LARGE, "params");
   CHECK(f.jobs.KillJob(one).ok());
   f.Sleep(1000, three);
   CHECK(three.eq("job-3"));
   f.clock.mono += 1000;
   f.Step();
   f.Sleep(1000, one);
   f.Sleep(1000, two);
}

static void test_finished_record_limits()
{
   {
      JobFx f;
      xstring id, running;
      f.Sleep(100000, running);
      for(int i = 0; i < 1000; i++)
         f.Sleep(0, id);
      CHECK(f.State("job-2") == LFTP_API_JOB_DONE);
      f.Sleep(0, id);
      ApiJobInfo info;
      CHECK(f.jobs.GetJob("job-2", &info).code == LFTP_API_ERR_NOT_FOUND);
      CHECK(f.State("job-3") == LFTP_API_JOB_DONE && f.State(running) == LFTP_API_JOB_RUNNING);
      CHECK(f.jobs.ListJobs(0, 10000, job_list()).ok());
      xarray_p<ApiJobInfo> &list = job_list();
      CHECK(f.jobs.ListJobs(0, 10000, list).ok() && list.count() == 1001);
   }
   {
      // the oldest by end goes first, not the oldest by creation
      JobQueueService::Limits limits;
      limits.finished_records = 2;
      JobFx f(limits);
      xstring late, early, last;
      f.Sleep(100, late);
      f.Sleep(50, early);
      f.clock.mono += 50;
      f.Step();
      f.clock.mono += 50;
      f.Step();
      f.Sleep(0, last);
      ApiJobInfo info;
      CHECK(f.jobs.GetJob(early, &info).code == LFTP_API_ERR_NOT_FOUND);
      CHECK(f.State(late) == LFTP_API_JOB_DONE && f.State(last) == LFTP_API_JOB_DONE);
   }
   {
      JobQueueService::Limits limits;
      limits.record_bytes = 6000;
      JobFx f(limits);
      xstring id, big;
      for(int i = 0; i < 100; i++)
         f.Sleep(0, id);
      ApiJobInfo info;
      CHECK(f.jobs.GetJob("job-1", &info).code == LFTP_API_ERR_NOT_FOUND);
      CHECK(f.jobs.GetJob("job-99", &info).ok());
      xarray_p<ApiJobInfo> &list = job_list();
      CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() >= 2 && list.count() < 100);
      // one that alone is over the memory keeps its counts and loses its errors
      xstring names[32];
      const char *paths[32];
      for(int i = 0; i < 32; i++) {
         append_times(names[i], "n", 200);
         names[i].appendf("%d", i);
         paths[i] = names[i];
      }
      lftp_api_action_t a;
      memset(&a, 0, sizeof(a));
      a.kind = LFTP_API_ACTION_FS_RM;
      a.session_id = f.sid;
      a.params.rm.paths = paths;
      a.params.rm.path_count = 32;
      f.Start(&a, big);
      const ApiJobInfo &j = f.Wait(big);
      CHECK(j.state == LFTP_API_JOB_FAILED && j.items_failed == 32);
      xarray_p<ApiFsItemError> &errors = job_errors();
      CHECK(f.jobs.GetJobErrors(big, errors).ok() && errors.count() == 0);
   }
}

static void check_only_job_left(JobFx &f, const xstring *ids, int count, const char *left)
{
   ApiJobInfo info;
   for(int i = 0; i < count; i++) {
      if(strcmp(ids[i], left) != 0)
         CHECK(f.jobs.GetJob(ids[i], &info).code == LFTP_API_ERR_NOT_FOUND);
   }
   xarray_p<ApiJobInfo> &list = job_list();
   CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() == 1 && !strcmp(S(list[0]->id), left));
}

static void test_several_records_go_in_one_walk()
{
   JobQueueService::Limits limits;
   limits.finished_records = 1;
   {
      JobFx f(limits);
      xstring ids[5];
      for(int i = 0; i < 5; i++)
         f.Sleep(100, ids[i]);
      f.clock.mono += 100;
      f.Step();
      check_only_job_left(f, ids, 5, ids[4]);
      CHECK(f.State(ids[4]) == LFTP_API_JOB_DONE);
   }
   JobFx f(limits);
   xstring ids[6];
   f.Rm("f1", ids[0]);
   f.Sleep(0, ids[1]);      // the oldest record is just ahead of the walk
   for(int i = 2; i < 6; i++)
      f.Rm("f1", ids[i]);
   f.jobs.ReleaseSession(f.sid);
   check_only_job_left(f, ids, 6, ids[5]);
   CHECK(f.State(ids[5]) == LFTP_API_JOB_CANCELLED && exists(f.a, "f1"));
}

static void open_job_ftp(JobFx &f, xstring &sid, bool verify = false)
{
   ApiSessionOpenParams p;
   xstring url;
   url.setf("ftp://alice:goodpass@127.0.0.1:%d", f.server->Port());
   p.url_or_host.set(url);
   p.verify = verify;
   ApiSessionInfo info;
   CHECK(f.sessions.OpenSession(p, &info).ok());
   sid.set(S(info.session_id));
}

static void test_a_later_start_checks_again()
{
   {
      // the directory was swapped for a link while the job waited
      JobFx f;
      xstring ops[16], id, moved;
      f.Fill(ops);
      f.Rm("f1", id);
      join_path(moved, f.root, "moved");
      CHECK(rename(f.a, moved) == 0 && symlink("b", f.a) == 0);
      // while there is no room no start is tried: one would be refused for good here
      f.jobs.Tick();
      CHECK(f.State(id) == LFTP_API_JOB_WAITING);
      CHECK(f.fs.CancelOperation(ops[0]).ok());
      CHECK(f.events.Enable(API_EVENT_ALL).ok());
      f.jobs.Tick();
      const ApiJobInfo &j = f.Job(id);
      CHECK(j.state == LFTP_API_JOB_FAILED && j.error_code == LFTP_API_ERR_POLICY_DENIED && *S(j.error_message));
      CHECK(j.start_ms == -1 && j.end_ms >= 0 && exists(f.b, "f1") && exists(moved, "f1"));
      xstring want;
      want.setf("state %s failed;failed %s %s;", id.get(), id.get(), S(j.error_message));
      expect_events(f, want);
   }
   {
      // a CONFLICT that has nothing to do with a verification is final: accepted in the
      // home directory, "DIR" can be the current one once the session is in "dir"
      MockFtpServer srv;
      srv.tree.AddDir("/home/alice/dir");
      srv.tree.AddFile("/home/alice/dir/x", "1");
      JobFx f;
      f.server = &srv;
      xstring sid, id, ops[16];
      open_job_ftp(f, sid, true);
      ApiSessionInfo info;
      for(int i = 0; i < 20000; i++) {
         CHECK(f.sessions.GetSession(sid, &info).ok());
         if(info.state != LFTP_API_SESSION_VERIFYING)
            break;
         f.Step();
      }
      CHECK(info.state == LFTP_API_SESSION_READY);
      f.Fill(ops);
      f.Rm("DIR", 0, id, sid);
      CHECK(f.State(id) == LFTP_API_JOB_WAITING);
      CHECK(f.sessions.ChangeRemoteDir(sid, "dir", false, &info).ok());
      CHECK(f.events.Enable(API_EVENT_ALL).ok());
      CHECK(f.fs.CancelOperation(ops[0]).ok());
      f.jobs.Tick();
      const ApiJobInfo &j = f.Job(id);
      CHECK(j.state == LFTP_API_JOB_FAILED && j.error_code == LFTP_API_ERR_CONFLICT);
      CHECK(j.start_ms == -1 && j.end_ms >= 0);
      xstring want;
      want.setf("state %s failed;failed %s %s;", id.get(), id.get(), S(j.error_message));
      expect_events(f, want);
      f.Pump(100);
      CHECK(srv.Count(" DELE ") == 0 && f.State(id) == LFTP_API_JOB_FAILED);
   }
}

// Ticks only the operations until the one of the job is over.
static void end_operation(JobFx &f, const char *job)
{
   xstring op_id;
   op_id.set(S(f.Job(job).op_id));
   for(int i = 0; i < 10000; i++) {
      ApiFsOperation op;
      CHECK(f.fs.GetOperation(op_id, &op).ok());
      if(op.state != LFTP_API_FS_RUNNING)
         return;
      SMTask::Schedule();
      f.fs.TickOperations();
      SMTask::CollectGarbage();
   }
   CHECK(!"the operation did not end");
}

static void test_the_end_wins_over_kill_and_suspend()
{
   for(int what = 0; what < 2; what++) {
      JobFx f;
      CHECK(f.events.Enable(API_EVENT_ALL).ok());
      xstring id;
      f.Rm("f1", id);
      end_operation(f, id);
      const ApiStatus st = what ? f.jobs.SuspendJob(id) : f.jobs.KillJob(id);
      CHECK(st.code == LFTP_API_ERR_CONFLICT && f.State(id) == LFTP_API_JOB_DONE);
      CHECK(f.Job(id).items_ok == 1 && f.Operations() == 0);
      expect_events(f, "created job-1 rm \"f1\";state job-1 running;state job-1 done;completed job-1 ;");
   }
   // a sleep whose time is over
   JobFx f;
   xstring id;
   f.Sleep(10, id);
   f.clock.mono += 10;
   CHECK(f.jobs.KillJob(id).code == LFTP_API_ERR_CONFLICT && f.State(id) == LFTP_API_JOB_DONE);
}

static void test_job_events()
{
   JobFx f;
   xstring id;
   f.Rm("f2", id);
   (void)f.Wait(id);
   CHECK(f.events.LastSeq() == 0);        // off: nothing is published
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   f.Rm("f1", id);
   (void)f.Wait(id);
   expect_events(f, "created job-2 rm \"f1\";state job-2 running;state job-2 done;completed job-2 ;");
   f.Rm("nothing", id);
   const ApiJobInfo &j = f.Wait(id);
   xstring want;
   want.setf("created job-3 rm \"nothing\";state job-3 running;state job-3 failed;failed job-3 %s;",
             S(j.error_message));
   expect_events(f, want);
   f.Sleep(100, id);
   CHECK(f.jobs.SuspendJob(id).ok() && f.jobs.ResumeJob(id).ok() && f.jobs.SuspendJob(id).ok());
   CHECK(f.jobs.KillJob(id).ok());
   expect_events(f, "created job-4 sleep 100ms;state job-4 running;state job-4 suspended;state job-4 running;"
                    "state job-4 suspended;state job-4 cancelled;");
   f.Sleep(0, id);
   expect_events(f, "created job-5 sleep 0s;state job-5 running;state job-5 done;completed job-5 ;");
   CHECK(f.jobs.ReleaseJob(id).ok());
   expect_events(f, "");
   // the numbers of the record are in the event
   f.Rm("x.o", id);
   (void)f.Wait(id);
   ReadResult r(f.events, f.cursor);
   CHECK(r.ev.count() == 4);
   CHECK(r.ev[0]->items_done == -1 && r.ev[0]->items_total == -1 && r.ev[0]->bytes_done == -1);
   CHECK(r.ev[3]->items_done == 1 && r.ev[3]->items_total == -1 && r.ev[3]->bytes_done == -1);
   CHECK(r.ev[3]->bytes_total == -1 && r.ev[3]->rate_bps == -1 && r.ev[3]->eta_sec == -1);
}

// Every event of a job names the job's type; the others have "".
static void test_events_name_the_job_type()
{
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   xstring rm, failed, sleep;
   f.Rm("f1", rm);
   (void)f.Wait(rm);
   f.Rm("nothing", failed);
   (void)f.Wait(failed);
   f.Sleep(0, sleep);
   ApiQueueInfo queue;
   CHECK(f.jobs.CreateQueue("q", 1, false, &queue).ok());
   ReadResult r(f.events, 0);
   CHECK(r.ev.count() == 13);
   for(int i = 0; i < r.ev.count(); i++) {
      const ApiEvent &e = *r.ev[i];
      const char *want = e.type == API_EVENT_QUEUE_UPDATED ? ""
                         : !strcmp(S(e.subject_id), sleep) ? "sleep" : "fs.rm";
      CHECK(!strcmp(S(e.job_type), want));
   }
}

static void add_remote_files(MockFtpServer &srv)
{
   static const char *const names[] = { "x", "y", "z" };
   for(int i = 0; i < 3; i++) {
      xstring path;
      path.setf("/home/alice/%s", names[i]);
      srv.tree.AddFile(path, "1");
   }
}

// Steps until the server has received `count` requests that hold `needle`.
static void wait_requests(JobFx &f, const char *needle, int count)
{
   for(int i = 0; i < 20000; i++) {
      if(f.server->Count(needle) >= count)
         return;
      f.Step();
   }
   CHECK(!"the request did not come");
}

static void wait_items(JobFx &f, const char *id, long long ok)
{
   for(int i = 0; i < 20000; i++) {
      if(f.Job(id).items_ok == ok)
         return;
      f.Step();
   }
   CHECK(!"the items were not counted");
}

static void start_remote_rm(JobFx &f, const char *sid, xstring &id, long timeout_ms = 0)
{
   const char *paths[] = { "x", "y", "z" };
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_RM;
   a.session_id = sid;
   a.params.rm.paths = paths;
   a.params.rm.path_count = 3;
   a.params.rm.limits.timeout_ms = timeout_ms;
   f.Start(&a, id);
}

static void test_suspend_and_kill_with_a_request_in_flight()
{
   {
      MockFtpServer srv;
      add_remote_files(srv);
      JobFx f;
      f.server = &srv;
      xstring sid, id;
      open_job_ftp(f, sid);
      srv.hold_verb.set("DELE");
      start_remote_rm(f, sid, id);
      wait_requests(f, " DELE ", 1);
      CHECK(f.jobs.SuspendJob(id).ok() && f.State(id) == LFTP_API_JOB_SUSPENDED);
      srv.Release();
      wait_items(f, id, 1);       // the answer is still taken
      f.Pump(100);
      CHECK(f.State(id) == LFTP_API_JOB_SUSPENDED && srv.Count(" DELE ") == 1);
      srv.hold_verb.set("DELE");
      CHECK(f.jobs.ResumeJob(id).ok());
      wait_requests(f, " DELE ", 2);
      CHECK(f.jobs.KillJob(id).ok());
      const ApiJobInfo &j = f.Job(id);
      CHECK(j.state == LFTP_API_JOB_CANCELLED && j.items_ok == 1 && j.items_failed == 0 && f.Operations() == 0);
   }
   {
      // a suspended job whose request is not answered times out
      MockFtpServer srv;
      add_remote_files(srv);
      JobFx f;
      f.server = &srv;
      xstring sid, id;
      open_job_ftp(f, sid);
      srv.stall_verb.set("DELE");
      start_remote_rm(f, sid, id, 200);
      wait_requests(f, " DELE ", 1);
      CHECK(f.jobs.SuspendJob(id).ok());
      const ApiJobInfo &j = f.Wait(id);
      CHECK(j.state == LFTP_API_JOB_FAILED && j.error_code == LFTP_API_ERR_TIMEOUT && f.Operations() == 0);
   }
}

static void test_progress_events()
{
   MockFtpServer srv;
   add_remote_files(srv);
   JobFx f;
   f.server = &srv;
   xstring sid, id;
   open_job_ftp(f, sid);
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   srv.hold_verb.set("DELE");
   start_remote_rm(f, sid, id);
   wait_requests(f, " DELE ", 1);
   expect_events(f, "created job-1 rm \"x\" \"y\" (+1 more);state job-1 running;");
   f.clock.mono += 500;
   f.Pump(3);
   expect_events(f, "");                     // no number changed
   CHECK(f.jobs.NextWaitMs() == -1);
   srv.Release();
   srv.hold_verb.set("DELE");
   wait_items(f, id, 1);
   ReadResult first(f.events, f.cursor);
   CHECK(first.ev.count() == 1 && first.ev[0]->type == API_EVENT_JOB_PROGRESS);
   CHECK(!strcmp(S(first.ev[0]->job_type), "fs.rm"));
   CHECK(first.ev[0]->items_done == 1 && first.ev[0]->items_total == -1 && first.ev[0]->bytes_done == -1);
   f.cursor = first.next;
   // within the interval: held back, with a deadline for it
   wait_requests(f, " DELE ", 2);
   srv.Release();
   srv.hold_verb.set("DELE");
   wait_items(f, id, 2);
   expect_events(f, "");
   CHECK(f.jobs.NextWaitMs() == 500);
   f.clock.mono += 499;
   f.Step();
   expect_events(f, "");
   CHECK(f.jobs.NextWaitMs() == 1);
   f.clock.mono += 1;
   f.Step();
   expect_events(f, "progress job-1 ;");
   CHECK(f.jobs.NextWaitMs() == -1);
   CHECK(f.jobs.SetProgressInterval(10000).ok());
   // not wanted: no sample and no wake-up
   CHECK(f.events.Enable(API_EVENT_JOB_STATE_CHANGED).ok());
   wait_requests(f, " DELE ", 3);
   srv.Release();
   f.clock.mono += 20000;
   const ApiJobInfo &j = f.Wait(id);
   CHECK(j.state == LFTP_API_JOB_DONE && j.items_ok == 3);
   expect_events(f, "state job-1 done;");
}

static void test_a_new_progress_interval_counts_at_once()
{
   MockFtpServer srv;
   add_remote_files(srv);
   JobFx f;
   f.server = &srv;
   xstring sid, id;
   open_job_ftp(f, sid);
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   CHECK(f.jobs.SetProgressInterval(10000).ok());
   srv.hold_verb.set("DELE");
   start_remote_rm(f, sid, id);
   wait_requests(f, " DELE ", 1);
   srv.Release();
   srv.hold_verb.set("DELE");
   wait_items(f, id, 1);
   (void)f.Events();
   CHECK(f.jobs.NextWaitMs() == 10000);
   CHECK(f.jobs.SetProgressInterval(250).ok());
   CHECK(f.jobs.NextWaitMs() == 250);
   f.clock.mono += 250;
   f.Step();
   expect_events(f, "progress job-1 ;");
   CHECK(f.jobs.KillJob(id).ok());
}

static void test_operation_wait_helper()
{
   MockFtpServer srv;
   add_remote_files(srv);
   JobFx f;
   f.server = &srv;
   xstring sid, local, remote;
   open_job_ftp(f, sid);
   CHECK(f.fs.StepWaitMs() == -1);
   start_remote_rm(f, sid, remote);
   CHECK(f.fs.StepWaitMs() == 10);
   f.Rm("f1", local);
   CHECK(f.fs.StepWaitMs() == 0);
   CHECK(f.jobs.SuspendJob(local).ok() && f.fs.StepWaitMs() == 10);
   CHECK(f.jobs.SuspendJob(remote).ok() && f.fs.StepWaitMs() == -1);
}

static void test_a_verifying_session_makes_jobs_wait()
{
   MockFtpServer srv;
   add_remote_files(srv);
   srv.tree.AddDir("/home/alice/dir");
   srv.tree.AddFile("/home/alice/dir/x", "2");
   JobFx f;
   f.server = &srv;
   xstring sid, id, ops[16];
   open_job_ftp(f, sid);
   f.Fill(ops);
   f.Rm("x", 0, id, sid);
   CHECK(f.State(id) == LFTP_API_JOB_WAITING);
   ApiSessionInfo info;
   CHECK(f.sessions.ChangeRemoteDir(sid, "dir", true, &info).ok() && info.state == LFTP_API_SESSION_VERIFYING);
   CHECK(f.fs.CancelOperation(ops[0]).ok());
   f.jobs.Tick();
   CHECK(f.State(id) == LFTP_API_JOB_WAITING);
   const ApiJobInfo &j = f.Wait(id);
   CHECK(j.state == LFTP_API_JOB_DONE);
   CHECK(f.sessions.GetSession(sid, &info).ok() && info.state == LFTP_API_SESSION_READY);
   // the directory of the time it was accepted
   CHECK(!srv.tree.Find("/home/alice/x") && srv.tree.Find("/home/alice/dir/x"));
}

static void test_release_session()
{
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   ApiSessionOpenParams p;
   xstring url;
   url.setf("file://%s", f.b.get());
   p.url_or_host.set(url);
   ApiSessionInfo other_info;
   CHECK(f.sessions.OpenSession(p, &other_info).ok());
   xstring other;
   other.set(S(other_info.session_id));

   xstring ended, running, suspended, theirs, sleeping, waiting, ops[16];
   f.Rm("f2", ended);
   end_operation(f, ended);
   f.Rm("f1", running);
   f.Rm("x.o", suspended);
   CHECK(f.jobs.SuspendJob(suspended).ok());
   f.Rm("f1", 0, theirs, other);
   f.Sleep(100000, sleeping);
   f.Fill(ops);
   f.Rm("y.o", waiting);
   (void)f.Events();
   f.jobs.ReleaseSession(0);
   f.jobs.ReleaseSession("");
   f.jobs.ReleaseSession("nobody");
   expect_events(f, "");
   f.jobs.ReleaseSession(f.sid);
   expect_events(f, "state job-1 done;completed job-1 ;state job-2 cancelled;state job-3 cancelled;"
                    "state job-6 cancelled;");
   CHECK(f.State(ended) == LFTP_API_JOB_DONE && f.State(running) == LFTP_API_JOB_CANCELLED);
   CHECK(f.State(suspended) == LFTP_API_JOB_CANCELLED && f.State(waiting) == LFTP_API_JOB_CANCELLED);
   CHECK(f.State(sleeping) == LFTP_API_JOB_RUNNING);
   CHECK(f.Wait(theirs).state == LFTP_API_JOB_DONE && !exists(f.b, "f1"));
   CHECK(exists(f.a, "f1") && exists(f.a, "x.o") && exists(f.a, "y.o") && !exists(f.a, "f2"));
}

static void test_destroyed_with_jobs_in_every_state()
{
   for(size_t s = 0; s < sizeof(all_states) / sizeof(all_states[0]); s++) {
      JobFx f;
      xstring done, failed, cancelled, running, suspended, waiting, sleeping;
      job_in_state(f, LFTP_API_JOB_DONE, done);
      f.Rm("nothing", failed);
      (void)f.Wait(failed);
      f.Rm("f2", cancelled);
      CHECK(f.jobs.KillJob(cancelled).ok());
      f.Rm("x.o", running);
      f.Rm("y.o", suspended);
      CHECK(f.jobs.SuspendJob(suspended).ok());
      f.Sleep(100000, sleeping);
      f.Fill();
      f.Rm("f2", waiting);
      if(s == 0)
         CHECK(f.State(waiting) == LFTP_API_JOB_WAITING);
   }
   // and before the operations of the service are gone
   ActionFx a;
   ApiEventBus events;
   {
      JobQueueService jobs(a.fs, a.sessions, events);
      lftp_api_action_t act;
      memset(&act, 0, sizeof(act));
      const char *one[] = { "f1" };
      act.kind = LFTP_API_ACTION_FS_RM;
      act.session_id = a.sid;
      act.params.rm.paths = one;
      act.params.rm.path_count = 1;
      ApiJobInfo info;
      CHECK(jobs.StartJob(&act, &info).ok() && a.Operations() == 1);
   }
   CHECK(a.Operations() == 0);
}

static bool holds(const char *text, const char *secret)
{
   return strstr(S(text), secret) != 0;
}

static void test_records_and_events_hold_no_password()
{
   MockFtpServer srv;
   srv.echo_password = true;
   JobFx f;
   f.server = &srv;
   xstring sid, id;
   open_job_ftp(f, sid);
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   f.Rm("nope", "x-goodpass", id, sid);
   const ApiJobInfo &j = f.Wait(id);
   CHECK(j.state == LFTP_API_JOB_FAILED && j.items_failed == 2);
   CHECK(holds(j.error_message, "***") && !holds(j.error_message, "goodpass"));
   CHECK(!holds(j.label, "goodpass") && holds(j.label, "x-***"));
   xarray_p<ApiFsItemError> &errors = job_errors();
   CHECK(f.jobs.GetJobErrors(id, errors).ok() && errors.count() == 2);
   for(int i = 0; i < errors.count(); i++) {
      CHECK(!holds(errors[i]->path, "goodpass") && !holds(errors[i]->message, "goodpass"));
      CHECK(holds(errors[i]->message, "***"));
   }
   CHECK(!strcmp(S(errors[1]->path), "x-***"));
   CHECK(!strstr(f.Events(), "goodpass"));
   // errors that are there when the session goes
   srv.hold_verb.set("DELE x");
   f.Rm("y-goodpass", "x", id, sid);
   wait_requests(f, " DELE x\n", 1);
   CHECK(f.jobs.GetJobErrors(id, errors).ok() && errors.count() == 1);
   CHECK(!strcmp(S(errors[0]->path), "y-***"));
   CHECK(f.sessions.CloseSession(sid, true).ok());
   f.jobs.ReleaseSession(sid);
   CHECK(f.State(id) == LFTP_API_JOB_CANCELLED);
   CHECK(f.jobs.GetJobErrors(id, errors).ok() && errors.count() == 1);
   CHECK(!strcmp(S(errors[0]->path), "y-***") && !holds(errors[0]->message, "goodpass"));
}

// Through the operation of a job, its id being known, no more is seen than through the job.
static void test_item_errors_of_a_jobs_operation_are_masked()
{
   MockFtpServer srv;
   srv.echo_password = true;
   JobFx f;
   f.server = &srv;
   xstring sid, id;
   open_job_ftp(f, sid);
   srv.hold_verb.set("DELE x");
   f.Rm("y-goodpass", "x", id, sid);
   wait_requests(f, " DELE x\n", 1);
   xarray_p<ApiFsItemError> &errors = job_errors();
   CHECK(f.fs.GetItemErrors(f.Job(id).op_id, errors).ok() && errors.count() == 1);
   CHECK(!strcmp(S(errors[0]->path), "y-***") && !holds(errors[0]->message, "goodpass"));
   CHECK(f.jobs.KillJob(id).ok());
   // an operation of the caller's own gives its operands as they are
   srv.Release();
   const char *paths[] = { "z-goodpass" };
   lftp_api_fs_rm_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = 1;
   ApiFsOperation op;
   CHECK(f.fs.StartRm(sid, p, &op).ok());
   xstring op_id;
   op_id.set(S(op.op_id));
   for(int i = 0; i < 20000 && op.state == LFTP_API_FS_RUNNING; i++) {
      f.Step();
      CHECK(f.fs.GetOperation(op_id, &op).ok());
   }
   CHECK(f.fs.GetItemErrors(op_id, errors).ok() && errors.count() == 1);
   CHECK(!strcmp(S(errors[0]->path), "z-goodpass"));
}

// A job takes only the errors it does not have yet, so that none is masked twice.
// Without the session its password cannot be looked for: the path is hidden.
static void test_item_errors_from_an_index_and_without_the_session()
{
   JobFx f;
   const char *paths[] = { "missing-1", "missing-2" };
   lftp_api_fs_rm_params_t p;
   memset(&p, 0, sizeof(p));
   p.paths = paths;
   p.path_count = 2;
   FsStartOptions opt;
   opt.owned = true;
   ApiFsOperation op;
   CHECK(f.fs.StartRm(f.sid, p, &op, &opt).ok());
   xstring op_id;
   op_id.set(S(op.op_id));
   for(int i = 0; i < 10000 && op.state == LFTP_API_FS_RUNNING; i++) {
      f.Step();
      CHECK(f.fs.GetOperation(op_id, &op).ok());
   }
   xarray_p<ApiFsItemError> &errors = job_errors();
   CHECK(f.fs.GetItemErrors(op_id, errors).ok() && errors.count() == 2);
   CHECK(!strcmp(S(errors[0]->path), "missing-1"));
   CHECK(f.fs.GetItemErrors(op_id, errors, 1).ok() && errors.count() == 1);
   CHECK(!strcmp(S(errors[0]->path), "missing-2"));
   CHECK(f.fs.GetItemErrors(op_id, errors, 2).ok() && errors.count() == 0);
   CHECK(f.fs.GetItemErrors(op_id, errors, 5).ok() && errors.count() == 0);
   expect_error(f.fs.GetItemErrors(op_id, errors, -1), LFTP_API_ERR_INVALID_ARGUMENT, "first");
   CHECK(f.sessions.CloseSession(f.sid, true).ok());
   CHECK(f.fs.GetItemErrors(op_id, errors).ok() && errors.count() == 2);
   for(int i = 0; i < errors.count(); i++)
      CHECK(!strcmp(S(errors[i]->path), "***") && *S(errors[i]->message));
}

static void test_a_job_behind_a_verifying_one_starts_at_the_next_tick()
{
   MockFtpServer srv;
   add_remote_files(srv);
   srv.tree.AddDir("/home/alice/dir");
   srv.tree.AddFile("/home/alice/dir/x", "2");
   JobFx f;
   f.server = &srv;
   xstring sid, first, second, ops[16];
   open_job_ftp(f, sid);
   f.Fill(ops);
   f.Rm("x", 0, first, sid);
   ApiSessionInfo info;
   CHECK(f.sessions.ChangeRemoteDir(sid, "dir", true, &info).ok() && info.state == LFTP_API_SESSION_VERIFYING);
   CHECK(f.fs.CancelOperation(ops[0]).ok());
   f.Rm("f1", second);        // behind the older one
   CHECK(f.State(first) == LFTP_API_JOB_WAITING && f.State(second) == LFTP_API_JOB_WAITING);
   f.jobs.Tick();
   CHECK(f.State(first) == LFTP_API_JOB_WAITING && f.State(second) == LFTP_API_JOB_RUNNING);
   CHECK(f.Wait(first).state == LFTP_API_JOB_DONE && f.Wait(second).state == LFTP_API_JOB_DONE);
}

// ---- typed queues ------------------------------------------------------------

static xarray_p<ApiQueueInfo> &queue_list()
{
   static xarray_p<ApiQueueInfo> pool[4];
   static unsigned used;
   return pool[used++ % 4];
}

static void new_queue(JobFx &f, xstring &qid, int parallel = 0, bool frozen = false)
{
   ApiQueueInfo info;
   CHECK(f.jobs.CreateQueue("", parallel, frozen, &info).ok());
   qid.set(S(info.id));
}

static void sleep_action(lftp_api_action_t &a, long long ms)
{
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_SLEEP;
   a.params.sleep.duration_ms = ms;
}

static void add_item(JobFx &f, const char *qid, const lftp_api_action_t &a, xstring &id, long position)
{
   ApiJobInfo info;
   const ApiStatus st = f.jobs.AddItem(qid, &a, position, &info);
   if(!st.ok())
      (void)fprintf(stderr, "AddItem: %d %s\n", static_cast<int>(st.code), S(st.message));
   CHECK(st.ok() && info.state == LFTP_API_JOB_WAITING && !strcmp(S(info.queue_id), qid));
   id.set(S(info.id));
}

static void add_sleep(JobFx &f, const char *qid, long long ms, xstring &id, long position = -1)
{
   lftp_api_action_t a;
   sleep_action(a, ms);
   add_item(f, qid, a, id, position);
}

// mkdir of one path in the file: session's directory.
static void add_mkdir(JobFx &f, const char *qid, const char *path, xstring &id, long position = -1)
{
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_MKDIR;
   a.session_id = f.sid;
   a.params.paths.paths = &path;
   a.params.paths.path_count = 1;
   add_item(f, qid, a, id, position);
}

// rm of one path on `session` (0: the file: session in "a").
static void add_rm(JobFx &f, const char *qid, const char *path, xstring &id, const char *session = 0)
{
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_RM;
   a.session_id = session ? session : f.sid.get();
   a.params.rm.paths = &path;
   a.params.rm.path_count = 1;
   add_item(f, qid, a, id, -1);
}

// The ids of the waiting items, in order.
static void expect_items(JobFx &f, const char *qid, const char *want)
{
   xarray_p<ApiJobInfo> &list = job_list();
   CHECK(f.jobs.ListItems(qid, 0, 10000, list).ok());
   xstring got;
   got.set("");
   for(int i = 0; i < list.count(); i++) {
      CHECK(list[i]->state == LFTP_API_JOB_WAITING && !strcmp(S(list[i]->queue_id), qid));
      got.appendf("%s%s", i ? " " : "", S(list[i]->id));
   }
   if(strcmp(got, want) != 0) {
      (void)fprintf(stderr, "items of %s \"%s\"\nwanted \"%s\"\n", qid, got.get(), want);
      exit(1);
   }
}

static void expect_queue(JobFx &f, const char *qid, long waiting, long active)
{
   ApiQueueInfo info;
   CHECK(f.jobs.GetQueue(qid, &info).ok());
   if(info.waiting != waiting || info.active != active) {
      (void)fprintf(stderr, "%s: waiting %ld active %ld, wanted %ld %ld\n", qid, info.waiting, info.active,
                    waiting, active);
      exit(1);
   }
}

// The queue.updated events after `cursor`, as "id text items_total;".
static void expect_queue_events(JobFx &f, unsigned long long &cursor, const char *want)
{
   ReadResult r(f.events, cursor, API_EVENT_QUEUE_UPDATED, 10000);
   CHECK(r.code == LFTP_API_OK && r.lost == 0);
   cursor = r.next;
   xstring got;
   got.set("");
   for(int i = 0; i < r.ev.count(); i++)
      got.appendf("%s %s %lld;", S(r.ev[i]->subject_id), S(r.ev[i]->text), r.ev[i]->items_total);
   if(strcmp(got, want) != 0) {
      (void)fprintf(stderr, "queue events \"%s\"\nwanted \"%s\"\n", got.get(), want);
      exit(1);
   }
}

static void test_queues_are_created_listed_and_deleted()
{
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   unsigned long long cursor = 0;
   ApiQueueInfo info;
   CHECK(f.jobs.CreateQueue("first", 0, false, &info).ok());
   CHECK(!strcmp(S(info.id), "queue-1") && !strcmp(S(info.name), "first"));
   CHECK(info.parallel == 1 && !info.frozen && info.waiting == 0 && info.active == 0);
   CHECK(f.jobs.CreateQueue(info.name, 16, true, &info).ok());     // the name points into *out
   CHECK(!strcmp(S(info.id), "queue-2") && !strcmp(S(info.name), "first") && info.parallel == 16 && info.frozen);
   CHECK(f.jobs.GetQueue(info.id, &info).ok() && !strcmp(S(info.id), "queue-2") && info.frozen);
   xarray_p<ApiQueueInfo> &list = queue_list();
   CHECK(f.jobs.ListQueues(list).ok() && list.count() == 2);
   CHECK(!strcmp(S(list[0]->id), "queue-1") && !strcmp(S(list[1]->id), "queue-2"));
   expect_queue_events(f, cursor, "queue-1 created 0;queue-2 created 0;");

   expect_error(f.jobs.CreateQueue("x", 17, false, &info), LFTP_API_ERR_INVALID_ARGUMENT, "parallel");
   expect_error(f.jobs.CreateQueue("x", -1, false, &info), LFTP_API_ERR_INVALID_ARGUMENT, "parallel");
   CHECK(!*S(info.id));
   xstring name;
   append_times(name, "n", 256);
   CHECK(f.jobs.CreateQueue(name, 1, false, &info).ok() && !strcmp(S(info.name), name));
   name.append('n');
   expect_error(f.jobs.CreateQueue(name, 1, false, &info), LFTP_API_ERR_INVALID_ARGUMENT, "name");
   expect_error(f.jobs.CreateQueue("a\nb", 1, false, &info), LFTP_API_ERR_INVALID_ARGUMENT, "name");
   expect_error(f.jobs.CreateQueue("a\x7f", 1, false, &info), LFTP_API_ERR_INVALID_ARGUMENT, "name");
   CHECK(f.jobs.CreateQueue(0, 1, false, &info).ok() && !*S(info.name));
   CHECK(!strcmp(S(info.id), "queue-4"));

   expect_error(f.jobs.GetQueue(0, &info), LFTP_API_ERR_INVALID_ARGUMENT, "queue_id");
   expect_error(f.jobs.GetQueue("queue-99", &info), LFTP_API_ERR_NOT_FOUND, "queue_id");
   expect_error(f.jobs.FreezeQueue("queue-99"), LFTP_API_ERR_NOT_FOUND, "queue_id");
   expect_error(f.jobs.StartQueue("queue-99"), LFTP_API_ERR_NOT_FOUND, "queue_id");
   expect_error(f.jobs.SetParallel("queue-99", 1), LFTP_API_ERR_NOT_FOUND, "queue_id");
   expect_error(f.jobs.SetParallel("queue-1", 0), LFTP_API_ERR_INVALID_ARGUMENT, "parallel");
   expect_error(f.jobs.SetParallel("queue-1", 17), LFTP_API_ERR_INVALID_ARGUMENT, "parallel");
   (void)f.Events();
   cursor = f.events.LastSeq();
   CHECK(f.jobs.FreezeQueue("queue-1").ok());
   CHECK(f.jobs.GetQueue("queue-1", &info).ok() && info.frozen);
   CHECK(f.jobs.StartQueue("queue-1").ok());
   CHECK(f.jobs.SetParallel("queue-1", 2).ok());
   CHECK(f.jobs.GetQueue("queue-1", &info).ok() && !info.frozen && info.parallel == 2);
   CHECK(f.jobs.DeleteQueue("queue-1").ok());
   expect_queue_events(f, cursor,
                       "queue-1 frozen 0;queue-1 started 0;queue-1 parallel 0;queue-1 deleted 0;");
   expect_error(f.jobs.DeleteQueue("queue-1"), LFTP_API_ERR_NOT_FOUND, "queue_id");
   expect_error(f.jobs.GetQueue("queue-1", &info), LFTP_API_ERR_NOT_FOUND, "queue_id");
   CHECK(f.jobs.CreateQueue("", 0, false, &info).ok() && !strcmp(S(info.id), "queue-5"));

   for(int i = 4; i < 64; i++)
      CHECK(f.jobs.CreateQueue("", 0, false, &info).ok());
   expect_error(f.jobs.CreateQueue("", 0, false, &info), LFTP_API_ERR_RATE_LIMITED, "name");
   CHECK(f.jobs.ListQueues(list).ok() && list.count() == 64);
   CHECK(f.jobs.DeleteQueue("queue-2").ok());
   CHECK(f.jobs.CreateQueue("", 0, false, &info).ok());
}

// A queue's name is kept for as long as the queue: a password of a URL in it is
// masked before it is stored.
static void test_queue_names_hold_no_password()
{
   static const struct { const char *given, *shown; } rows[] = {
      { "backup of ftp://bob:S3ntinel@host/", "backup of ftp://bob:***@host/" },
      { "ftp://bob:S3nti nel@host/", "ftp://bob:***@host/" },
      { "ftp://bob:S3n/ti nel@host/dir", "ftp://bob:***@host/dir" },
      { "ftp://a:S3ntinel@h1/ ftp://b:S3ntinel2@h2/", "ftp://a:***@h1/ ftp://b:***@h2/" },
      { "ftp://a:S3ntinel@h1 sftp://b:S3nti nel@h2", "ftp://a:***@h1 sftp://b:***@h2" },
      // no password in a URL: byte for byte
      { "night: a@b 50% %41 +1 #2 ?x;y&<z> \"q\" [v] {w} \\ \xc3\xa9",
        "night: a@b 50% %41 +1 #2 ?x;y&<z> \"q\" [v] {w} \\ \xc3\xa9" },
      { "from ftp://bob@host/a b to file:/tmp/x", "from ftp://bob@host/a b to file:/tmp/x" },
   };
   const int count = sizeof(rows) / sizeof(rows[0]);
   JobFx f;
   ApiQueueInfo info;
   for(int i = 0; i < count; i++) {
      CHECK(f.jobs.CreateQueue(rows[i].given, 1, false, &info).ok());
      CHECK(!strcmp(S(info.name), rows[i].shown));
      CHECK(f.jobs.GetQueue(info.id, &info).ok() && !strcmp(S(info.name), rows[i].shown));
   }
   xarray_p<ApiQueueInfo> &list = queue_list();
   CHECK(f.jobs.ListQueues(list).ok() && list.count() == count);
   for(int i = 0; i < count; i++)
      CHECK(!strcmp(S(list[i]->name), rows[i].shown));

   // "***" is longer than a short password: the stored name keeps the limit too,
   // and no character is split
   xstring name, want;
   name.set("ftp://u:p@");
   append_times(name, "h", 246);
   want.set("ftp://u:***@");
   append_times(want, "h", 244);
   CHECK(name.length() == 256 && f.jobs.CreateQueue(name, 1, false, &info).ok());
   CHECK(!strcmp(S(info.name), want));
   name.set("ftp://u:p@");
   append_times(name, "h", 243);
   name.append("\xc3\xa9h");
   want.set("ftp://u:***@");
   append_times(want, "h", 243);
   CHECK(name.length() == 256 && f.jobs.CreateQueue(name, 1, false, &info).ok());
   CHECK(!strcmp(S(info.name), want));
   // the caller's text is what the limit refuses
   name.set("ftp://u:");
   append_times(name, "p", 250);
   name.append("@h/");
   expect_error(f.jobs.CreateQueue(name, 1, false, &info), LFTP_API_ERR_INVALID_ARGUMENT, "name");
}

// The ids of the jobs that went to RUNNING since `cursor`, in order.
static void add_started(JobFx &f, unsigned long long &cursor, xstring &out)
{
   ReadResult r(f.events, cursor, API_EVENT_JOB_STATE_CHANGED, 10000);
   CHECK(r.code == LFTP_API_OK && r.lost == 0);
   cursor = r.next;
   for(int i = 0; i < r.ev.count(); i++) {
      if(!strcmp(S(r.ev[i]->text), "running"))
         out.appendf("%s ", S(r.ev[i]->subject_id));
   }
}

static void test_queue_items_run_in_order()
{
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   unsigned long long cursor = 0, started_cursor = 0;
   xstring q, n1, n2, n3, n4, n5;
   new_queue(f, q);
   add_mkdir(f, q, "n1", n1);
   add_mkdir(f, q, "n2", n2);
   add_mkdir(f, q, "n3", n3, 0);
   add_mkdir(f, q, "n4", n4, 1);
   add_mkdir(f, q, "n5", n5, 99);
   expect_items(f, q, "job-3 job-4 job-1 job-2 job-5");
   expect_queue(f, q, 5, 0);
   // adding starts nothing
   CHECK(f.Operations() == 0 && !exists(f.a, "n3") && f.jobs.NextWaitMs() > 0 && f.jobs.NextWaitMs() <= 100);
   expect_queue_events(f, cursor,
                       "queue-1 created 0;queue-1 item_added 1;queue-1 item_added 2;queue-1 item_added 3;"
                       "queue-1 item_added 4;queue-1 item_added 5;");

   xarray_p<ApiJobInfo> &list = job_list();
   CHECK(f.jobs.ListItems(q, 1, 2, list).ok() && list.count() == 2);
   CHECK(!strcmp(S(list[0]->id), "job-4") && !strcmp(S(list[1]->id), "job-1"));
   CHECK(f.jobs.ListItems(q, 0, 0, list).ok() && list.count() == 5);
   CHECK(f.jobs.ListItems(q, 10, 0, list).ok() && list.count() == 0);
   expect_error(f.jobs.ListItems(q, -1, 0, list), LFTP_API_ERR_INVALID_ARGUMENT, "offset");
   expect_error(f.jobs.ListItems(q, 0, -1, list), LFTP_API_ERR_INVALID_ARGUMENT, "max_count");
   expect_error(f.jobs.ListItems("queue-9", 0, 0, list), LFTP_API_ERR_NOT_FOUND, "queue_id");

   lftp_api_action_t a;
   sleep_action(a, 0);
   ApiJobInfo info;
   expect_error(f.jobs.AddItem(q, &a, -2, &info), LFTP_API_ERR_INVALID_ARGUMENT, "position");
   expect_error(f.jobs.AddItem("queue-9", &a, -1, &info), LFTP_API_ERR_NOT_FOUND, "queue_id");
   expect_error(f.jobs.AddItem(0, &a, -1, &info), LFTP_API_ERR_INVALID_ARGUMENT, "queue_id");
   expect_error(f.jobs.AddItem(q, 0, -1, &info), LFTP_API_ERR_INVALID_ARGUMENT, "action");
   const char *url = "ftp://host/x";
   a.kind = LFTP_API_ACTION_FS_MKDIR;
   a.session_id = f.sid;
   a.params.paths.paths = &url;
   a.params.paths.path_count = 1;
   a.params.paths.parents = 0;
   CHECK(!f.jobs.AddItem(q, &a, -1, &info).ok() && !*S(info.id));
   CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() == 5);
   expect_queue_events(f, cursor, "");

   xstring order;
   order.set("");
   for(int i = 0; i < 10000 && !is_final(f.State(n5)); i++) {
      f.Step();
      ApiQueueInfo qi;
      CHECK(f.jobs.GetQueue(q, &qi).ok() && qi.active <= 1);
      add_started(f, started_cursor, order);
   }
   CHECK(!strcmp(order, "job-3 job-4 job-1 job-2 job-5 "));
   expect_queue(f, q, 0, 0);
   const xstring *const ids[] = { &n1, &n2, &n3, &n4, &n5 };
   for(int i = 0; i < 5; i++) {
      CHECK(f.State(*ids[i]) == LFTP_API_JOB_DONE && !strcmp(S(f.Job(*ids[i]).queue_id), q));
      xstring dir;
      dir.setf("n%d", i + 1);
      CHECK(exists(f.a, dir));
   }
   expect_queue_events(f, cursor,
                       "queue-1 item_removed 4;queue-1 item_removed 3;queue-1 item_removed 2;"
                       "queue-1 item_removed 1;queue-1 item_removed 0;");
   CHECK(f.jobs.NextWaitMs() == -1);

   // the queue id may point into *out
   CHECK(f.jobs.GetJob(n1, &info).ok());
   sleep_action(a, 0);
   CHECK(f.jobs.AddItem(info.queue_id, &a, -1, &info).ok() && !strcmp(S(info.queue_id), q));
}

static void test_queue_items_move_delete_and_kill()
{
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   xstring q1, q2, s1, s2, s3, s4;
   new_queue(f, q1, 0, true);
   new_queue(f, q2, 0, true);
   add_sleep(f, q1, 1000, s1);
   add_sleep(f, q1, 1000, s2);
   add_sleep(f, q1, 1000, s3);
   add_sleep(f, q2, 1000, s4);
   unsigned long long cursor = f.events.LastSeq();
   CHECK(f.jobs.MoveItem(s3, 0, 0).ok());
   expect_items(f, q1, "job-3 job-1 job-2");
   CHECK(f.jobs.MoveItem(s3, "", -1).ok());
   expect_items(f, q1, "job-1 job-2 job-3");
   // the position is the one it has afterwards
   CHECK(f.jobs.MoveItem(s1, q1, 1).ok());
   expect_items(f, q1, "job-2 job-1 job-3");
   expect_queue_events(f, cursor, "queue-1 item_moved 3;queue-1 item_moved 3;queue-1 item_moved 3;");
   CHECK(f.jobs.MoveItem(s1, q2, 0).ok());
   expect_items(f, q1, "job-2 job-3");
   expect_items(f, q2, "job-1 job-4");
   CHECK(!strcmp(S(f.Job(s1).queue_id), q2) && f.State(s1) == LFTP_API_JOB_WAITING);
   expect_queue_events(f, cursor, "queue-1 item_moved 2;queue-2 item_moved 2;");
   CHECK(f.jobs.MoveItem(s2, q1, 5).ok());
   expect_items(f, q1, "job-3 job-2");

   expect_error(f.jobs.MoveItem(s2, 0, -2), LFTP_API_ERR_INVALID_ARGUMENT, "position");
   expect_error(f.jobs.MoveItem(s2, "queue-9", -1), LFTP_API_ERR_NOT_FOUND, "to_queue_id");
   expect_error(f.jobs.MoveItem("job-99", 0, -1), LFTP_API_ERR_NOT_FOUND, "job_id");
   expect_error(f.jobs.MoveItem(0, 0, -1), LFTP_API_ERR_INVALID_ARGUMENT, "job_id");
   expect_error(f.jobs.DeleteItem("job-99"), LFTP_API_ERR_NOT_FOUND, "job_id");
   expect_items(f, q1, "job-3 job-2");

   expect_error(f.jobs.SuspendJob(s2), LFTP_API_ERR_CONFLICT, "job_id");
   expect_error(f.jobs.ResumeJob(s2), LFTP_API_ERR_CONFLICT, "job_id");
   expect_error(f.jobs.ReleaseJob(s2), LFTP_API_ERR_CONFLICT, "job_id");
   cursor = f.events.LastSeq();
   CHECK(f.jobs.DeleteItem(s4).ok());
   CHECK(f.State(s4) == LFTP_API_JOB_CANCELLED && f.Job(s4).start_ms == -1 && f.Job(s4).end_ms >= 0);
   CHECK(!strcmp(S(f.Job(s4).queue_id), q2));
   expect_items(f, q2, "job-1");
   expect_error(f.jobs.DeleteItem(s4), LFTP_API_ERR_CONFLICT, "job_id");
   expect_error(f.jobs.MoveItem(s4, q1, -1), LFTP_API_ERR_CONFLICT, "job_id");
   CHECK(f.jobs.KillJob(s1).ok() && f.State(s1) == LFTP_API_JOB_CANCELLED);
   expect_items(f, q2, "");
   expect_queue(f, q2, 0, 0);
   expect_queue_events(f, cursor, "queue-2 item_removed 1;queue-2 item_removed 0;");
   CHECK(f.jobs.ReleaseJob(s4).ok());

   // running, suspended and ended items cannot be moved or deleted
   CHECK(f.jobs.StartQueue(q1).ok());
   f.Step();
   CHECK(f.State(s3) == LFTP_API_JOB_RUNNING);
   expect_error(f.jobs.MoveItem(s3, q2, -1), LFTP_API_ERR_CONFLICT, "job_id");
   expect_error(f.jobs.DeleteItem(s3), LFTP_API_ERR_CONFLICT, "job_id");
   CHECK(f.jobs.SuspendJob(s3).ok());
   expect_error(f.jobs.MoveItem(s3, q2, -1), LFTP_API_ERR_CONFLICT, "job_id");
   expect_error(f.jobs.DeleteItem(s3), LFTP_API_ERR_CONFLICT, "job_id");
   CHECK(f.jobs.ResumeJob(s3).ok());

   // nor direct jobs that wait
   xstring ops[16], direct;
   f.Fill(ops);
   f.Rm("f1", direct);
   CHECK(f.State(direct) == LFTP_API_JOB_WAITING);
   expect_error(f.jobs.MoveItem(direct, q2, -1), LFTP_API_ERR_CONFLICT, "job_id");
   expect_error(f.jobs.DeleteItem(direct), LFTP_API_ERR_CONFLICT, "job_id");
}

// An item keeps its session and the directory of the time it was added.
static void test_a_queue_item_keeps_its_directory()
{
   JobFx f;
   xstring q1, q2, x;
   new_queue(f, q1, 0, true);
   new_queue(f, q2);
   add_rm(f, q1, "x.o", x);
   f.Cd(f.b);
   CHECK(f.jobs.MoveItem(x, q2, -1).ok());
   CHECK(!strcmp(S(f.Job(x).session_id), f.sid));
   CHECK(f.Wait(x).state == LFTP_API_JOB_DONE);
   CHECK(!exists(f.a, "x.o") && exists(f.b, "x.o"));
}

// The next item would start in this very step: what is done with it before that
// counts. A directory that was made twice would fail the second time.
static void test_a_queue_item_changed_in_the_step_of_its_start()
{
   for(int what = 0; what < 5; what++) {
      JobFx f;
      CHECK(f.events.Enable(API_EVENT_ALL).ok());
      unsigned long long cursor = 0;
      xstring q, other, one, two, three, order;
      new_queue(f, q);
      new_queue(f, other, 0, true);
      add_mkdir(f, q, "one", one);
      add_mkdir(f, q, "two", two);
      add_mkdir(f, q, "three", three);
      f.Step();
      CHECK(f.State(one) == LFTP_API_JOB_RUNNING);
      end_operation(f, one);
      CHECK(f.State(one) == LFTP_API_JOB_RUNNING && f.State(two) == LFTP_API_JOB_WAITING);
      switch(what) {
      case 0: CHECK(f.jobs.DeleteItem(two).ok()); break;
      case 1: CHECK(f.jobs.KillJob(two).ok()); break;
      case 2: CHECK(f.jobs.MoveItem(two, 0, -1).ok()); break;
      case 3: CHECK(f.jobs.MoveItem(two, other, -1).ok()); break;
      default: CHECK(f.jobs.FreezeQueue(q).ok()); break;
      }
      f.Pump(200);
      order.set("");
      add_started(f, cursor, order);
      CHECK(f.State(one) == LFTP_API_JOB_DONE && exists(f.a, "one"));
      if(what < 2) {
         CHECK(!strcmp(order, "job-1 job-3 "));
         CHECK(f.State(two) == LFTP_API_JOB_CANCELLED && !exists(f.a, "two"));
         CHECK(f.State(three) == LFTP_API_JOB_DONE && exists(f.a, "three"));
      } else if(what == 2) {
         CHECK(!strcmp(order, "job-1 job-3 job-2 "));
         CHECK(f.State(two) == LFTP_API_JOB_DONE && exists(f.a, "two"));
      } else if(what == 3) {
         CHECK(!strcmp(order, "job-1 job-3 "));
         CHECK(f.State(two) == LFTP_API_JOB_WAITING && !exists(f.a, "two"));
         CHECK(f.jobs.StartQueue(other).ok());
         CHECK(f.Wait(two).state == LFTP_API_JOB_DONE && exists(f.a, "two"));
         add_started(f, cursor, order);
         CHECK(!strcmp(order, "job-1 job-3 job-2 "));
      } else {
         CHECK(!strcmp(order, "job-1 "));
         CHECK(!exists(f.a, "two") && !exists(f.a, "three"));
         expect_items(f, q, "job-2 job-3");
      }
      CHECK(f.Operations() == 0);
   }
   // taken back before any step
   JobFx f;
   xstring q, id;
   new_queue(f, q);
   add_mkdir(f, q, "never", id);
   CHECK(f.jobs.DeleteItem(id).ok());
   f.Pump(20);
   CHECK(!exists(f.a, "never") && f.Operations() == 0 && f.jobs.NextWaitMs() == -1);
}

static void test_queue_freeze_and_parallel()
{
   JobFx f;
   xstring q, ids[5];
   new_queue(f, q, 3);
   for(int i = 0; i < 5; i++)
      add_sleep(f, q, 1000, ids[i]);
   f.Step();
   expect_queue(f, q, 2, 3);
   CHECK(f.State(ids[2]) == LFTP_API_JOB_RUNNING && f.State(ids[3]) == LFTP_API_JOB_WAITING);
   CHECK(f.jobs.NextWaitMs() == 1000);     // nothing can start before a place is free
   // a suspended job keeps its place
   CHECK(f.jobs.SuspendJob(ids[0]).ok());
   f.Step();
   expect_queue(f, q, 2, 3);
   // lowering the number stops nothing
   CHECK(f.jobs.SetParallel(q, 1).ok());
   expect_queue(f, q, 2, 3);
   f.clock.mono += 1000;
   f.Step();
   CHECK(f.State(ids[1]) == LFTP_API_JOB_DONE && f.State(ids[2]) == LFTP_API_JOB_DONE);
   expect_queue(f, q, 2, 1);        // the suspended one holds the only place
   CHECK(f.jobs.NextWaitMs() == -1);
   CHECK(f.jobs.ResumeJob(ids[0]).ok());
   expect_queue(f, q, 2, 1);
   f.clock.mono += 1000;
   f.Step();
   CHECK(f.State(ids[0]) == LFTP_API_JOB_DONE && f.State(ids[3]) == LFTP_API_JOB_RUNNING);
   expect_queue(f, q, 1, 1);
   // a freeze lets what runs finish
   CHECK(f.jobs.FreezeQueue(q).ok());
   f.clock.mono += 1000;
   f.Step();
   CHECK(f.State(ids[3]) == LFTP_API_JOB_DONE && f.State(ids[4]) == LFTP_API_JOB_WAITING);
   expect_queue(f, q, 1, 0);
   CHECK(f.jobs.NextWaitMs() == -1);
   CHECK(f.jobs.StartQueue(q).ok());
   CHECK(f.jobs.NextWaitMs() > 0 && f.jobs.NextWaitMs() <= 100);
   f.Step();
   CHECK(f.State(ids[4]) == LFTP_API_JOB_RUNNING);
   // raising it starts more at the next step
   CHECK(f.jobs.SetParallel(q, 2).ok());
   add_sleep(f, q, 1000, ids[0]);
   CHECK(f.State(ids[0]) == LFTP_API_JOB_WAITING);
   f.Step();
   CHECK(f.State(ids[0]) == LFTP_API_JOB_RUNNING);
}

static void test_queue_goes_on_after_failed_and_cancelled_items()
{
   {
      JobFx f;
      xstring q, bad, f1, sleep, f2;
      new_queue(f, q);
      add_rm(f, q, "nothing", bad);
      add_rm(f, q, "f1", f1);
      add_sleep(f, q, 100000, sleep);
      add_rm(f, q, "f2", f2);
      CHECK(f.Wait(bad).state == LFTP_API_JOB_FAILED);
      CHECK(f.Wait(f1).state == LFTP_API_JOB_DONE);
      f.Pump(3);
      CHECK(f.State(sleep) == LFTP_API_JOB_RUNNING && f.State(f2) == LFTP_API_JOB_WAITING);
      CHECK(f.jobs.KillJob(sleep).ok());
      CHECK(f.Wait(f2).state == LFTP_API_JOB_DONE);
      CHECK(!exists(f.a, "f1") && !exists(f.a, "f2"));
      expect_queue(f, q, 0, 0);
   }
   // one that is refused when it is its turn
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   unsigned long long cursor = 0;
   xstring q, refused_item, next, moved;
   new_queue(f, q);
   add_rm(f, q, "f1", refused_item);
   add_sleep(f, q, 0, next);
   join_path(moved, f.root, "moved");
   CHECK(rename(f.a, moved) == 0 && symlink("b", f.a) == 0);
   f.Step();
   CHECK(f.State(refused_item) == LFTP_API_JOB_FAILED);
   CHECK(f.Job(refused_item).error_code == LFTP_API_ERR_POLICY_DENIED && f.Job(refused_item).start_ms == -1);
   CHECK(f.State(next) == LFTP_API_JOB_DONE && exists(f.b, "f1"));
   expect_queue(f, q, 0, 0);
   expect_queue_events(f, cursor,
                       "queue-1 created 0;queue-1 item_added 1;queue-1 item_added 2;"
                       "queue-1 item_removed 1;queue-1 item_removed 0;");
}

static void test_the_operation_limit_makes_a_queue_wait()
{
   JobFx f;
   xstring q, other, ops[16], first, behind, theirs;
   new_queue(f, q, 16);
   new_queue(f, other);
   f.Fill(ops);
   add_rm(f, q, "f1", first);
   add_sleep(f, q, 0, behind);
   add_sleep(f, other, 0, theirs);
   f.jobs.Tick();
   // the head waits and holds back its queue, not the other one
   CHECK(f.State(first) == LFTP_API_JOB_WAITING && f.State(behind) == LFTP_API_JOB_WAITING);
   CHECK(f.State(theirs) == LFTP_API_JOB_DONE);
   CHECK(f.jobs.NextWaitMs() > 0 && f.jobs.NextWaitMs() <= 100);
   expect_items(f, q, "job-1 job-2");
   CHECK(f.fs.CancelOperation(ops[0]).ok());
   f.jobs.Tick();
   CHECK(f.State(first) == LFTP_API_JOB_RUNNING && f.State(behind) == LFTP_API_JOB_DONE);
   CHECK(f.Wait(first).state == LFTP_API_JOB_DONE && !exists(f.a, "f1"));
}

// Places for operations come free one at a time: every queue and the direct jobs
// get one in turn.
static void test_queues_take_turns()
{
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   unsigned long long cursor = 0;
   xstring ops[16], a, b, direct[3], in_a[3], in_b[3], order;
   new_queue(f, a, 16);
   new_queue(f, b, 16);
   f.Fill(ops);
   for(int i = 0; i < 3; i++)
      f.Rm("f1", direct[i]);
   for(int i = 0; i < 3; i++)
      add_rm(f, a, "f1", in_a[i]);
   for(int i = 0; i < 3; i++)
      add_rm(f, b, "f1", in_b[i]);
   f.jobs.Tick();
   f.jobs.Tick();
   order.set("");
   add_started(f, cursor, order);
   CHECK(!strcmp(order, ""));
   for(int i = 0; i < 6; i++) {
      CHECK(f.fs.CancelOperation(ops[i]).ok());
      f.jobs.Tick();
   }
   add_started(f, cursor, order);
   CHECK(!strcmp(order, "job-1 job-4 job-7 job-2 job-5 job-8 "));
}

static void test_a_verifying_session_holds_back_its_queue()
{
   MockFtpServer srv;
   add_remote_files(srv);
   srv.tree.AddDir("/home/alice/dir");
   srv.tree.AddFile("/home/alice/dir/x", "2");
   JobFx f;
   f.server = &srv;
   xstring sid, q, other, first, behind, theirs;
   open_job_ftp(f, sid);
   new_queue(f, q, 16);
   new_queue(f, other);
   add_rm(f, q, "x", first, sid);
   add_sleep(f, q, 0, behind);
   add_sleep(f, other, 0, theirs);
   ApiSessionInfo info;
   CHECK(f.sessions.ChangeRemoteDir(sid, "dir", true, &info).ok() && info.state == LFTP_API_SESSION_VERIFYING);
   const char *path = "y";
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_RM;
   a.session_id = sid;
   a.params.rm.paths = &path;
   a.params.rm.path_count = 1;
   ApiJobInfo ji;
   CHECK(f.jobs.AddItem(q, &a, -1, &ji).code == LFTP_API_ERR_CONFLICT);
   f.jobs.Tick();
   CHECK(f.State(first) == LFTP_API_JOB_WAITING && f.State(behind) == LFTP_API_JOB_WAITING);
   CHECK(f.State(theirs) == LFTP_API_JOB_DONE);
   CHECK(f.jobs.NextWaitMs() > 0 && f.jobs.NextWaitMs() <= 100);
   CHECK(f.Wait(first).state == LFTP_API_JOB_DONE && f.Wait(behind).state == LFTP_API_JOB_DONE);
   // the directory of the time it was added
   CHECK(!srv.tree.Find("/home/alice/x") && srv.tree.Find("/home/alice/dir/x"));
}

static void test_deleting_a_queue()
{
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   xstring q, ids[4];
   new_queue(f, q, 2);
   for(int i = 0; i < 4; i++)
      add_sleep(f, q, 1000, ids[i]);
   f.Step();
   CHECK(f.jobs.SuspendJob(ids[1]).ok());
   unsigned long long cursor = f.events.LastSeq();
   CHECK(f.jobs.DeleteQueue(q).ok());
   expect_queue_events(f, cursor, "queue-1 deleted 0;");
   CHECK(f.State(ids[0]) == LFTP_API_JOB_RUNNING && f.State(ids[1]) == LFTP_API_JOB_SUSPENDED);
   CHECK(f.State(ids[2]) == LFTP_API_JOB_CANCELLED && f.State(ids[3]) == LFTP_API_JOB_CANCELLED);
   for(int i = 0; i < 4; i++)
      CHECK(!strcmp(S(f.Job(ids[i]).queue_id), q));
   expect_error(f.jobs.MoveItem(ids[0], 0, -1), LFTP_API_ERR_CONFLICT, "job_id");
   CHECK(f.jobs.ResumeJob(ids[1]).ok());
   f.clock.mono += 1000;
   f.Step();
   CHECK(f.State(ids[0]) == LFTP_API_JOB_DONE && f.State(ids[1]) == LFTP_API_JOB_DONE);
   expect_queue_events(f, cursor, "");
   CHECK(f.jobs.NextWaitMs() == -1);
}

static void test_release_session_cancels_queue_items()
{
   JobFx f;
   ApiSessionOpenParams p;
   xstring url;
   url.setf("file://%s", f.b.get());
   p.url_or_host.set(url);
   ApiSessionInfo other_info;
   CHECK(f.sessions.OpenSession(p, &other_info).ok());
   xstring other;
   other.set(S(other_info.session_id));

   xstring q1, q2, i1, i2, i3, i4, i5, i6;
   new_queue(f, q1, 0, true);
   new_queue(f, q2, 0, true);
   add_rm(f, q1, "f1", i1);
   add_rm(f, q1, "f1", i2, other);
   add_rm(f, q1, "f2", i3);
   add_sleep(f, q1, 0, i4);
   add_rm(f, q1, "f2", i5, other);
   add_rm(f, q2, "x.o", i6);
   f.jobs.ReleaseSession(f.sid);
   CHECK(f.State(i1) == LFTP_API_JOB_CANCELLED && f.State(i3) == LFTP_API_JOB_CANCELLED);
   CHECK(f.State(i6) == LFTP_API_JOB_CANCELLED);
   expect_items(f, q1, "job-2 job-4 job-5");
   expect_queue(f, q1, 3, 0);
   expect_queue(f, q2, 0, 0);
}

// With one place in the queue: the released item gives it to the next one.
static void test_release_session_gives_the_place_to_another_session()
{
   JobFx f;
   ApiSessionOpenParams p;
   xstring url;
   url.setf("file://%s", f.b.get());
   p.url_or_host.set(url);
   ApiSessionInfo other_info;
   CHECK(f.sessions.OpenSession(p, &other_info).ok());
   xstring other;
   other.set(S(other_info.session_id));

   xstring q, mine, theirs;
   new_queue(f, q, 1);
   add_rm(f, q, "f1", mine);
   add_rm(f, q, "f1", theirs, other);
   f.jobs.Tick();
   CHECK(f.State(mine) == LFTP_API_JOB_RUNNING && f.State(theirs) == LFTP_API_JOB_WAITING);
   f.jobs.ReleaseSession(f.sid);
   CHECK(f.State(mine) == LFTP_API_JOB_CANCELLED && f.State(theirs) == LFTP_API_JOB_WAITING);
   expect_queue(f, q, 1, 0);
   f.jobs.Tick();
   CHECK(f.State(theirs) == LFTP_API_JOB_RUNNING);
   CHECK(f.Wait(theirs).state == LFTP_API_JOB_DONE);
   CHECK(!exists(f.b, "f1") && exists(f.a, "f1"));
}

// The jobs that go on without their queue keep their places among the jobs that
// have not ended, and give them back.
static void test_jobs_of_a_deleted_queue_stay_counted()
{
   JobQueueService::Limits limits;
   limits.live_jobs = 3;
   JobFx f(limits);
   xstring q, ran, suspended, killed, id;
   new_queue(f, q, 16);
   add_sleep(f, q, 100, ran);
   add_sleep(f, q, 100000, suspended);
   add_sleep(f, q, 100000, killed);
   f.jobs.Tick();
   CHECK(f.jobs.SuspendJob(suspended).ok());
   CHECK(f.jobs.DeleteQueue(q).ok());
   lftp_api_action_t a;
   sleep_action(a, 100000);
   ApiJobInfo info;
   CHECK(f.jobs.StartJob(&a, &info).code == LFTP_API_ERR_RATE_LIMITED);
   // one ends by itself, one is killed suspended, one running
   f.clock.mono += 100;
   f.jobs.Tick();
   CHECK(f.State(ran) == LFTP_API_JOB_DONE);
   f.Sleep(100000, id);
   CHECK(f.jobs.StartJob(&a, &info).code == LFTP_API_ERR_RATE_LIMITED);
   CHECK(f.jobs.KillJob(suspended).ok() && f.jobs.KillJob(killed).ok());
   f.Sleep(100000, id);
   f.Sleep(100000, id);
   CHECK(f.jobs.StartJob(&a, &info).code == LFTP_API_ERR_RATE_LIMITED);
}

static void test_queue_limits()
{
   {
      JobQueueService::Limits limits;
      limits.queue_items = 3;
      limits.queues = 2;
      JobFx f(limits);
      xstring q1, q2, ids[3];
      new_queue(f, q1);
      new_queue(f, q2);
      ApiQueueInfo qi;
      expect_error(f.jobs.CreateQueue("", 0, false, &qi), LFTP_API_ERR_RATE_LIMITED, "name");
      add_sleep(f, q1, 0, ids[0]);
      add_sleep(f, q1, 0, ids[1]);
      add_sleep(f, q2, 0, ids[2]);
      lftp_api_action_t a;
      sleep_action(a, 0);
      ApiJobInfo info;
      expect_error(f.jobs.AddItem(q2, &a, -1, &info), LFTP_API_ERR_RATE_LIMITED, "queue_id");
      CHECK(!*S(info.id));
      CHECK(f.jobs.DeleteItem(ids[0]).ok());
      add_sleep(f, q2, 0, ids[0]);
      f.Step();                       // started items no longer wait
      add_sleep(f, q2, 0, ids[0]);
      add_sleep(f, q2, 0, ids[1]);
   }
   {
      // the parameters of waiting items count
      ActionFx probe;
      lftp_api_action_t a;
      sleep_action(a, 1000);
      Ref<ApiAction> act;
      CHECK(ApiAction::Create(&a, probe.fs, probe.sessions, &act).ok());
      JobQueueService::Limits limits;
      limits.param_bytes = 2 * act->ParamBytes();
      JobFx f(limits);
      xstring q, one, two;
      new_queue(f, q, 0, true);
      add_sleep(f, q, 1000, one);
      add_sleep(f, q, 1000, two);
      ApiJobInfo info;
      expect_error(f.jobs.AddItem(q, &a, -1, &info), LFTP_API_ERR_PAYLOAD_TOO_LARGE, "params");
      expect_error(f.jobs.StartJob(&a, &info), LFTP_API_ERR_PAYLOAD_TOO_LARGE, "params");
      CHECK(f.jobs.DeleteItem(one).ok());
      add_sleep(f, q, 1000, one);
      CHECK(f.jobs.DeleteQueue(q).ok());
      CHECK(f.jobs.StartJob(&a, &info).ok() && f.jobs.StartJob(&a, &info).ok());
   }
   {
      // waiting items are not active jobs; a queue waits for the limit of those
      JobQueueService::Limits limits;
      limits.live_jobs = 2;
      JobFx f(limits);
      xstring q, ids[3], one, two;
      new_queue(f, q, 16);
      for(int i = 0; i < 3; i++)
         add_sleep(f, q, 100000, ids[i]);
      f.Sleep(100000, one);
      f.Sleep(100000, two);
      lftp_api_action_t a;
      sleep_action(a, 0);
      ApiJobInfo info;
      CHECK(f.jobs.StartJob(&a, &info).code == LFTP_API_ERR_RATE_LIMITED);
      f.Step();
      expect_queue(f, q, 3, 0);
      CHECK(f.jobs.KillJob(one).ok());
      f.Step();
      expect_queue(f, q, 2, 1);
      CHECK(f.State(ids[0]) == LFTP_API_JOB_RUNNING);
      CHECK(f.jobs.StartJob(&a, &info).code == LFTP_API_ERR_RATE_LIMITED);
      CHECK(f.jobs.KillJob(ids[0]).ok() && f.jobs.KillJob(two).ok());
      f.Step();
      expect_queue(f, q, 0, 2);
   }
}

// A step does a bounded amount of work, and asks for the next one at once.
static void test_a_queue_of_sleeps_of_zero()
{
   JobFx f;
   xstring q, first, last, id;
   new_queue(f, q);
   add_sleep(f, q, 0, first);
   for(int i = 0; i < 198; i++)
      add_sleep(f, q, 0, id);
   add_sleep(f, q, 0, last);
   f.jobs.Tick();
   CHECK(f.State(first) == LFTP_API_JOB_DONE && f.State(last) == LFTP_API_JOB_WAITING);
   CHECK(f.jobs.NextWaitMs() == 0);
   for(int i = 0; i < 200 && f.State(last) != LFTP_API_JOB_DONE; i++)
      f.jobs.Tick();
   CHECK(f.State(last) == LFTP_API_JOB_DONE && f.jobs.NextWaitMs() == -1);
}

// Items that are cancelled before they start never push out what has been done.
static void test_cancelled_queue_items_do_not_push_out_results()
{
   {
      JobFx f;
      xstring done[5], q, frozen2, id;
      for(int i = 0; i < 5; i++)
         f.Sleep(0, done[i]);
      new_queue(f, q, 0, true);
      new_queue(f, frozen2, 0, true);
      lftp_api_action_t a;
      sleep_action(a, 0);
      ApiJobInfo info;
      // 10 000 items, at the end, the front and the middle of two queues
      for(int i = 0; i < 10000; i++) {
         const long position = i % 10 == 0 ? 0 : i % 7 == 0 ? i / 4 : -1;
         CHECK(f.jobs.AddItem(i % 5 == 4 ? frozen2.get() : q.get(), &a, position, &info).ok());
         id.set(S(info.id));
      }
      expect_error(f.jobs.AddItem(q, &a, -1, &info), LFTP_API_ERR_RATE_LIMITED, "queue_id");
      // moves and deletions among them
      xstring some;
      for(int i = 0; i < 100; i++) {
         some.setf("job-%d", 6 + i * 97);
         CHECK(f.jobs.MoveItem(some, q, i * 50L).ok());
         some.setf("job-%d", 7 + i * 97);
         CHECK(f.jobs.DeleteItem(some).ok());
      }
      ApiQueueInfo one, two;
      CHECK(f.jobs.GetQueue(q, &one).ok() && f.jobs.GetQueue(frozen2, &two).ok());
      CHECK(one.waiting + two.waiting == 9900);
      xarray_p<ApiJobInfo> &list = job_list();
      CHECK(f.jobs.ListItems(q, 0, 10000, list).ok() && list.count() == one.waiting);
      CHECK(f.jobs.ListItems(q, one.waiting - 1, 10, list).ok() && list.count() == 1);
      f.Step();
      CHECK(f.jobs.DeleteQueue(q).ok() && f.jobs.DeleteQueue(frozen2).ok());
      for(int i = 0; i < 5; i++)
         CHECK(f.State(done[i]) == LFTP_API_JOB_DONE);
      CHECK(f.jobs.ListJobs(0, 10000, list).ok() && list.count() == 1000);
   }
   // one that ran before it was cancelled is a result like any other
   JobQueueService::Limits limits;
   limits.finished_records = 3;
   JobFx f(limits);
   xstring done, ran, q, never, newer, next, ops[16], waiting;
   f.Sleep(0, done);
   f.Sleep(100000, ran);
   CHECK(f.jobs.KillJob(ran).ok());
   new_queue(f, q, 0, true);
   add_sleep(f, q, 0, never);
   CHECK(f.jobs.DeleteItem(never).ok());
   CHECK(f.State(done) == LFTP_API_JOB_DONE && f.State(never) == LFTP_API_JOB_CANCELLED);
   // those that never started go first, but the newest of them stays
   add_sleep(f, q, 0, newer);
   CHECK(f.jobs.DeleteItem(newer).ok());
   ApiJobInfo info;
   CHECK(f.jobs.GetJob(never, &info).code == LFTP_API_ERR_NOT_FOUND);
   CHECK(f.State(done) == LFTP_API_JOB_DONE && f.State(ran) == LFTP_API_JOB_CANCELLED);
   CHECK(f.State(newer) == LFTP_API_JOB_CANCELLED);
   // only then do the oldest of the others go
   f.Sleep(0, next);
   CHECK(f.jobs.GetJob(done, &info).code == LFTP_API_ERR_NOT_FOUND);
   CHECK(f.State(ran) == LFTP_API_JOB_CANCELLED && f.State(next) == LFTP_API_JOB_DONE);
   CHECK(f.State(newer) == LFTP_API_JOB_CANCELLED);
   // a waiting job that is killed can be read as well
   f.Fill(ops);
   f.Rm("f1", waiting);
   CHECK(f.jobs.KillJob(waiting).ok() && f.State(waiting) == LFTP_API_JOB_CANCELLED);
   CHECK(f.jobs.GetJob(newer, &info).code == LFTP_API_ERR_NOT_FOUND);
}

static void test_destroyed_with_queue_items_in_every_state()
{
   {
      JobFx f;
      xstring q, frozen, deleted, ids[16];
      new_queue(f, q, 4);
      new_queue(f, frozen, 0, true);
      new_queue(f, deleted);
      add_rm(f, q, "nothing", ids[0]);
      (void)f.Wait(ids[0]);
      add_sleep(f, q, 0, ids[1]);
      (void)f.Wait(ids[1]);
      add_rm(f, q, "x.o", ids[2]);
      add_rm(f, q, "y.o", ids[3]);
      add_sleep(f, q, 100000, ids[4]);
      add_sleep(f, q, 100000, ids[5]);
      add_rm(f, q, "f1", ids[6]);
      add_rm(f, frozen, "f2", ids[7]);
      add_sleep(f, frozen, 1, ids[8]);
      add_sleep(f, deleted, 100000, ids[9]);
      add_sleep(f, deleted, 1, ids[10]);
      CHECK(f.jobs.DeleteItem(ids[8]).ok());
      f.jobs.Tick();
      CHECK(f.jobs.SuspendJob(ids[3]).ok());
      CHECK(f.jobs.DeleteQueue(deleted).ok());
      CHECK(f.State(ids[2]) == LFTP_API_JOB_RUNNING && f.State(ids[6]) == LFTP_API_JOB_WAITING);
      CHECK(f.State(ids[9]) == LFTP_API_JOB_RUNNING);
   }
   // and before the operations of the service are gone
   ActionFx a;
   ApiEventBus events;
   {
      JobQueueService jobs(a.fs, a.sessions, events);
      ApiQueueInfo qi;
      CHECK(jobs.CreateQueue("", 0, false, &qi).ok());
      const char *one = "f1";
      lftp_api_action_t act;
      memset(&act, 0, sizeof(act));
      act.kind = LFTP_API_ACTION_FS_RM;
      act.session_id = a.sid;
      act.params.rm.paths = &one;
      act.params.rm.path_count = 1;
      ApiJobInfo info;
      CHECK(jobs.AddItem(qi.id, &act, -1, &info).ok() && jobs.AddItem(qi.id, &act, -1, &info).ok());
      CHECK(a.Operations() == 0);
      jobs.Tick();
      CHECK(a.Operations() == 1);
   }
   CHECK(a.Operations() == 0);
}

// ---- jobs in an ApiContext ---------------------------------------------------

struct ContextFx {
   ActionFx files;               // the directories only; destroyed after the context
   ApiContext ctx;
   xstring file_sid;

   ContextFx()
   {
      CHECK(ctx.ClearAllowedLocalDirs().ok() && ctx.AddAllowedLocalDir(files.root).ok());
      xstring url;
      url.setf("file://%s", files.a.get());
      Open(url, file_sid);
   }
   void Open(const char *url, xstring &sid)
   {
      ApiSessionOpenParams p;
      p.url_or_host.set(url);
      p.verify = false;
      ApiSessionInfo info;
      CHECK(ctx.OpenSession(p, &info).ok());
      sid.set(S(info.session_id));
   }
   void Rm(const char *sid, const char *path, xstring &id)
   {
      lftp_api_action_t a;
      memset(&a, 0, sizeof(a));
      a.kind = LFTP_API_ACTION_FS_RM;
      a.session_id = sid;
      a.params.rm.paths = &path;
      a.params.rm.path_count = 1;
      ApiJobInfo info;
      CHECK(ctx.Jobs().StartJob(&a, &info).ok());
      id.set(S(info.id));
   }
   lftp_api_job_state_t State(const char *id)
   {
      ApiJobInfo info;
      CHECK(ctx.Jobs().GetJob(id, &info).ok());
      return info.state;
   }
   void Fill(const char *sid)
   {
      lftp_api_fs_list_params_t p;
      memset(&p, 0, sizeof(p));
      p.path = "";
      for(int i = 0; i < 16; i++) {
         ApiFsOperation op;
         const ApiStatus st = ctx.Filesystem().StartList(sid, p, &op);
         if(st.code == LFTP_API_ERR_RATE_LIMITED)
            break;
         CHECK(st.ok());
      }
   }
};

// A mask that is refused leaves the progress interval in force too.
static void test_context_refused_events_keep_the_interval()
{
   MockFtpServer srv;
   add_remote_files(srv);
   ContextFx f;
   xstring url, sid;
   url.setf("ftp://alice:goodpass@127.0.0.1:%d", srv.Port());
   f.Open(url, sid);
   CHECK(f.ctx.EnableEvents(API_EVENT_ALL, 10000).ok());
   CHECK(f.ctx.EnableEvents(0, 250).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(f.ctx.EnableEvents(API_EVENT_ALL + 1, 250).code == LFTP_API_ERR_INVALID_ARGUMENT);
   srv.hold_verb.set("DELE");
   const char *paths[] = { "x", "y" };
   lftp_api_action_t a;
   rm_action(a, sid, paths, 2);
   ApiJobInfo info;
   CHECK(f.ctx.Jobs().StartJob(&a, &info).ok());
   // the first item is counted, the request for the second one is held
   bool released = false;
   for(int i = 0; i < 20000 && !(released && srv.Count(" DELE ") == 2); i++) {
      if(!released && srv.Count(" DELE ") == 1) {
         srv.Release();
         srv.hold_verb.set("DELE");
         released = true;
      }
      srv.Step();
      f.ctx.Step();
      usleep(300);
   }
   ApiJobInfo now;
   CHECK(f.ctx.Jobs().GetJob(info.id, &now).ok() && now.state == LFTP_API_JOB_RUNNING && now.items_ok == 1);
   // the next progress event is due at the end of the interval of 10 s
   CHECK(f.ctx.Jobs().NextWaitMs() > 1000);
   CHECK(f.ctx.Jobs().KillJob(info.id).ok());
}

static void test_context_session_changes_cancel_jobs()
{
   for(int what = 0; what < 4; what++) {
      ContextFx f;
      xstring mine, theirs;
      // port 1: never reached, as nothing here steps
      f.Open("ftp://alice:pw@127.0.0.1:1", mine);
      f.Open("ftp://alice:pw@127.0.0.1:1", theirs);
      xstring running, suspended, waiting, other, local;
      f.Rm(mine, "r", running);
      f.Rm(mine, "s", suspended);
      CHECK(f.ctx.Jobs().SuspendJob(suspended).ok());
      f.Rm(theirs, "o", other);
      f.Fill(theirs);
      f.Rm(mine, "w", waiting);
      f.Rm(f.file_sid, "f1", local);
      CHECK(f.State(waiting) == LFTP_API_JOB_WAITING && f.State(local) == LFTP_API_JOB_WAITING);
      ApiSessionInfo info;
      // a refused call cancels nothing
      CHECK(!f.ctx.LoginSession(mine, "", "x", false, &info).ok());
      CHECK(!f.ctx.CloseSession("nobody", true).ok());
      CHECK(f.State(running) == LFTP_API_JOB_RUNNING && f.State(waiting) == LFTP_API_JOB_WAITING);
      switch(what) {
      case 0: CHECK(f.ctx.LoginSession(mine, "bob", "other", false, &info).ok()); break;
      case 1: CHECK(f.ctx.AnonymousLoginSession(mine, false, &info).ok()); break;
      case 2: CHECK(f.ctx.AnonymousLoginSession(mine, true, &info).ok()); break;
      default: CHECK(f.ctx.CloseSession(mine, true).ok()); break;
      }
      CHECK(f.State(running) == LFTP_API_JOB_CANCELLED && f.State(suspended) == LFTP_API_JOB_CANCELLED);
      CHECK(f.State(waiting) == LFTP_API_JOB_CANCELLED);
      CHECK(f.State(other) == LFTP_API_JOB_RUNNING && f.State(local) == LFTP_API_JOB_WAITING);
      CHECK(f.ctx.Jobs().KillJob(other).ok());
   }
   // an operation that is over stays DONE when its session is closed
   ContextFx f;
   xstring id;
   f.Rm(f.file_sid, "f1", id);
   for(int i = 0; i < 10000 && exists(f.files.a, "f1"); i++) {
      SMTask::Schedule();
      f.ctx.Filesystem().TickOperations();
      SMTask::CollectGarbage();
   }
   CHECK(f.ctx.CloseSession(f.file_sid, true).ok());
   CHECK(f.State(id) == LFTP_API_JOB_DONE);
}

static void test_a_verifying_login_cancels_jobs()
{
   MockFtpServer srv;
   srv.tree.AddFile("/home/alice/x", "1");
   ContextFx f;
   xstring url, sid, running, waiting;
   url.setf("ftp://alice:goodpass@127.0.0.1:%d", srv.Port());
   f.Open(url, sid);
   f.Rm(sid, "x", running);
   f.Fill(f.file_sid);
   f.Rm(sid, "x", waiting);
   CHECK(f.State(running) == LFTP_API_JOB_RUNNING && f.State(waiting) == LFTP_API_JOB_WAITING);
   ApiSessionInfo info;
   CHECK(f.ctx.LoginSession(sid, "alice", "wrong", true, &info).ok());
   CHECK(info.state == LFTP_API_SESSION_VERIFYING);
   CHECK(f.State(running) == LFTP_API_JOB_CANCELLED && f.State(waiting) == LFTP_API_JOB_CANCELLED);
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   const char *path = "x";
   a.kind = LFTP_API_ACTION_FS_RM;
   a.session_id = sid;
   a.params.rm.paths = &path;
   a.params.rm.path_count = 1;
   ApiJobInfo job;
   CHECK(f.ctx.Jobs().StartJob(&a, &job).code == LFTP_API_ERR_CONFLICT && !*S(job.id));
   for(int i = 0; i < 20000 && info.state == LFTP_API_SESSION_VERIFYING; i++) {
      srv.Step();
      f.ctx.Step();
      srv.Step();
      usleep(300);
      CHECK(f.ctx.Sessions().GetSession(sid, &info).ok());
   }
   // the login failed; the jobs of before it do not come back
   CHECK(info.state == LFTP_API_SESSION_ERROR);
   CHECK(f.State(running) == LFTP_API_JOB_CANCELLED && f.State(waiting) == LFTP_API_JOB_CANCELLED);
   CHECK(srv.Count(" DELE ") == 0);
}

// The errors that a job has not taken yet hold paths with the password of their
// time. A login replaces it: they are masked before that.
static void test_a_login_masks_the_errors_of_the_old_password()
{
   for(int what = 0; what < 6; what++) {
      const bool over = what >= 3;      // the operation has ended; else one request is held
      MockFtpServer srv;
      srv.echo_password = true;
      ContextFx f;
      xstring url, sid, id, op_id;
      url.setf("ftp://alice:goodpass@127.0.0.1:%d", srv.Port());
      f.Open(url, sid);
      if(!over)
         srv.hold_verb.set("DELE x");
      const char *paths[] = { "y-goodpass", "x" };
      lftp_api_action_t a;
      memset(&a, 0, sizeof(a));
      a.kind = LFTP_API_ACTION_FS_RM;
      a.session_id = sid;
      a.params.rm.paths = paths;
      a.params.rm.path_count = over ? 1 : 2;
      ApiJobInfo job;
      CHECK(f.ctx.Jobs().StartJob(&a, &job).ok());
      id.set(S(job.id));
      op_id.set(S(job.op_id));
      // the operation goes on, but the job service takes nothing from it
      ApiFsOperation op;
      for(int i = 0; i < 20000; i++) {
         CHECK(f.ctx.Filesystem().GetOperation(op_id, &op).ok());
         if(over ? op.state != LFTP_API_FS_RUNNING : op.items_failed == 1 && srv.Saw(" DELE x\n"))
            break;
         srv.Step();
         SMTask::Schedule();
         f.ctx.Sessions().TickVerifications();
         f.ctx.Filesystem().TickOperations();
         SMTask::CollectGarbage();
         srv.Step();
         usleep(300);
      }
      CHECK(op.items_failed == 1 && (op.state == LFTP_API_FS_RUNNING) == !over);
      ApiSessionInfo info;
      switch(what % 3) {
      case 0: CHECK(f.ctx.LoginSession(sid, "bob", "other", false, &info).ok()); break;
      case 1: CHECK(f.ctx.AnonymousLoginSession(sid, false, &info).ok()); break;
      default: CHECK(f.ctx.LoginSession(sid, "alice", "wrong", true, &info).ok()); break;
      }
      CHECK(f.State(id) == (over ? LFTP_API_JOB_FAILED : LFTP_API_JOB_CANCELLED));
      xarray_p<ApiFsItemError> &errors = job_errors();
      CHECK(f.ctx.Jobs().GetJobErrors(id, errors).ok() && errors.count() == 1);
      CHECK(!strcmp(S(errors[0]->path), "y-***"));
      CHECK(!holds(errors[0]->message, "goodpass"));
      CHECK(f.ctx.Jobs().GetJob(id, &job).ok() && !holds(job.error_message, "goodpass") && !holds(job.label, "goodpass"));
   }
}

static void test_context_destroyed_with_jobs()
{
   ContextFx f;
   CHECK(f.ctx.Events().Enable(API_EVENT_ALL).ok());
   xstring ftp, running, suspended, waiting, done;
   f.Rm(f.file_sid, "f2", done);
   for(int i = 0; i < 10000 && f.State(done) != LFTP_API_JOB_DONE; i++)
      f.ctx.Step();
   CHECK(f.State(done) == LFTP_API_JOB_DONE);
   f.Open("ftp://alice:pw@127.0.0.1:1", ftp);
   f.Rm(ftp, "r", running);
   f.Rm(ftp, "s", suspended);
   CHECK(f.ctx.Jobs().SuspendJob(suspended).ok());
   f.Fill(f.file_sid);
   f.Rm(f.file_sid, "f1", waiting);
   CHECK(f.State(waiting) == LFTP_API_JOB_WAITING);
}

static long long real_ms()
{
   return ApiClock().MonotonicMs();
}

// Blocks between steps as a caller would; returns the number of steps.
static int block_until_done(ContextFx &f, const char *id)
{
   for(int steps = 1; steps < 100000; steps++) {
      f.ctx.Step();
      if(is_final(f.State(id)))
         return steps;
      SMTask::Block();
   }
   CHECK(!"the job did not end");
   return 0;
}

static void test_context_wakes_a_blocking_caller()
{
   ContextFx f;
   // With no timer at all Block() gives up after a second by itself. With this one a
   // Block() that was given no wake-up sleeps far beyond the bounds below, which
   // are wide so that a loaded machine stays under them.
   Timer far_timer(30);
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_SLEEP;
   a.params.sleep.duration_ms = 200;
   ApiJobInfo info;
   long long t0 = real_ms();
   CHECK(f.ctx.Jobs().StartJob(&a, &info).ok());
   const int steps = block_until_done(f, info.id);
   long long took = real_ms() - t0;
   CHECK(took >= 200 && took < 20000 && steps < 20);
   CHECK(f.State(info.id) == LFTP_API_JOB_DONE);

   // a tree that takes many steps
   const char *dir = "big";
   xstring big, sub;
   join_path(big, f.files.a, dir);
   make_dir(big);
   for(int i = 0; i < 40; i++) {
      sub.setf("%s/%d", big.get(), i);
      make_dir(sub);
      for(int k = 0; k < 40; k++) {
         xstring name;
         name.setf("f%d", k);
         write_file(sub, name);
      }
   }
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_FS_RM;
   a.session_id = f.file_sid;
   a.params.rm.paths = &dir;
   a.params.rm.path_count = 1;
   a.params.rm.recursive = 1;
   t0 = real_ms();
   CHECK(f.ctx.Jobs().StartJob(&a, &info).ok());
   const int rm_steps = block_until_done(f, info.id);
   took = real_ms() - t0;
   CHECK(rm_steps > 3 && took < 20000);
   CHECK(f.State(info.id) == LFTP_API_JOB_DONE && !exists(f.files.a, "big"));
}

static void test_context_runs_a_queue_for_a_blocking_caller()
{
   ContextFx f;
   Timer far_timer(30);       // see above
   ApiQueueInfo q;
   CHECK(f.ctx.Jobs().CreateQueue("", 0, false, &q).ok());
   lftp_api_action_t a;
   memset(&a, 0, sizeof(a));
   a.kind = LFTP_API_ACTION_SLEEP;
   a.params.sleep.duration_ms = 100;
   ApiJobInfo first, second;
   const long long t0 = real_ms();
   CHECK(f.ctx.Jobs().AddItem(q.id, &a, -1, &first).ok());
   CHECK(f.ctx.Jobs().AddItem(q.id, &a, -1, &second).ok());
   const int steps = block_until_done(f, second.id);
   const long long took = real_ms() - t0;
   CHECK(took >= 200 && took < 20000 && steps < 40);
   CHECK(f.State(first.id) == LFTP_API_JOB_DONE);
}

// ---- at and repeat schedules -------------------------------------------------

static void advance(JobFx &f, long long ms)
{
   f.clock.mono += ms;
   f.clock.wall += ms;
}

static ApiScheduleParams at_time(long long at_sec)
{
   ApiScheduleParams p;
   p.at_sec = at_sec;
   return p;
}

static ApiScheduleParams every(long long delay_ms, long max_count = 0, ApiRepeatStop stop = API_REPEAT_ALWAYS)
{
   ApiScheduleParams p;
   p.repeat = true;
   p.delay_ms = delay_ms;
   p.max_count = max_count;
   p.stop = stop;
   return p;
}

// Static, in turn: see scratch().
static xarray_p<ApiScheduleInfo> &schedule_list()
{
   static xarray_p<ApiScheduleInfo> pool[4];
   static unsigned used;
   return pool[used++ % 4];
}

static const ApiScheduleInfo &schedule(JobFx &f, const char *id)
{
   static ApiScheduleInfo pool[8];
   static unsigned used;
   ApiScheduleInfo &info = pool[used++ % 8];
   CHECK(f.jobs.GetSchedule(id, &info).ok());
   return info;
}

static void new_schedule(JobFx &f, const lftp_api_action_t &a, const ApiScheduleParams &p, xstring &id)
{
   ApiScheduleInfo info;
   const ApiStatus st = f.jobs.CreateSchedule(&a, p, &info);
   if(!st.ok())
      (void)fprintf(stderr, "CreateSchedule: %d %s\n", static_cast<int>(st.code), S(st.message));
   CHECK(st.ok());
   id.set(S(info.id));
}

static void sleep_schedule(JobFx &f, long long ms, const ApiScheduleParams &p, xstring &id)
{
   lftp_api_action_t a;
   sleep_action(a, ms);
   new_schedule(f, a, p, id);
}

static void rm_schedule(JobFx &f, const char *path, const ApiScheduleParams &p, xstring &id, const char *session = 0)
{
   lftp_api_action_t a;
   rm_action(a, session ? session : f.sid.get(), &path, 1);
   new_schedule(f, a, p, id);
}

static int schedule_count(JobFx &f)
{
   xarray_p<ApiScheduleInfo> &list = schedule_list();
   CHECK(f.jobs.ListSchedules(list).ok());
   return list.count();
}

// The records of the schedule's runs that are left.
static int records_of(JobFx &f, const char *sid)
{
   xarray_p<ApiJobInfo> &list = job_list();
   CHECK(f.jobs.ListJobs(0, 10000, list).ok());
   int n = 0;
   for(int i = 0; i < list.count(); i++) {
      if(!strcmp(list[i]->schedule_id, sid))
         n++;
   }
   return n;
}

static int job_count(JobFx &f)
{
   xarray_p<ApiJobInfo> &list = job_list();
   CHECK(f.jobs.ListJobs(0, 10000, list).ok());
   return list.count();
}

// Steps, with the clock standing, until run number `n` of the schedule has ended.
static const ApiScheduleInfo &wait_run(JobFx &f, const char *id, long n)
{
   for(int i = 0; i < 20000; i++) {
      const ApiScheduleInfo &s = schedule(f, id);
      CHECK(s.runs <= n);
      if(s.runs == n && s.last_state >= 0 && is_final(static_cast<lftp_api_job_state_t>(s.last_state)))
         return s;
      f.Step();
   }
   CHECK(!"the run did not end");
   return schedule(f, id);
}

static void expect_over(JobFx &f, const char *id, long runs, int last_state)
{
   const ApiScheduleInfo &s = schedule(f, id);
   CHECK(s.ended && s.next_run_ms == -1 && s.runs == runs && s.last_state == last_state);
}

// A day later, by both clocks, there is still no further run.
static void expect_no_more_runs(JobFx &f, const char *id, long runs)
{
   advance(f, 86400000);
   f.Pump(3);
   CHECK(schedule(f, id).runs == runs);
}

static void refused_schedule(JobFx &f, const lftp_api_action_t *a, const ApiScheduleParams &p, lftp_api_err_t code,
                             const char *field)
{
   ApiScheduleInfo info;
   info.id.set("stale");
   info.runs = 7;
   const int before = schedule_count(f);
   const ApiStatus st = f.jobs.CreateSchedule(a, p, &info);
   expect_error(st, code, field);
   CHECK(!*S(info.id) && info.runs == 0 && schedule_count(f) == before);
}

static void test_schedule_parameters_are_checked()
{
   JobFx f;
   const long long day = 86400000, most = LLONG_MAX / 1000;
   lftp_api_action_t a;
   sleep_action(a, 0);
   CHECK(f.jobs.CreateSchedule(&a, every(100), 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   const long long bad_times[] = { -1, most + 1, LLONG_MAX, LLONG_MIN };
   for(size_t i = 0; i < sizeof(bad_times) / sizeof(bad_times[0]); i++) {
      refused_schedule(f, &a, at_time(bad_times[i]), LFTP_API_ERR_INVALID_ARGUMENT, "at_sec");
      ApiScheduleParams p = every(100);
      p.at_sec = bad_times[i];
      refused_schedule(f, &a, p, LFTP_API_ERR_INVALID_ARGUMENT, "at_sec");
   }
   const long long bad_delays[] = { LLONG_MIN, -1, 0, 99, 365 * day + 1, LLONG_MAX };
   for(size_t i = 0; i < sizeof(bad_delays) / sizeof(bad_delays[0]); i++)
      refused_schedule(f, &a, every(bad_delays[i]), LFTP_API_ERR_INVALID_ARGUMENT, "delay_ms");
   refused_schedule(f, &a, every(100, -1), LFTP_API_ERR_INVALID_ARGUMENT, "max_count");
   const int bad_stops[] = { -1, 3, 1000 };
   for(size_t i = 0; i < sizeof(bad_stops) / sizeof(bad_stops[0]); i++) {
      // as a C caller can put it there
      ApiScheduleParams p = every(100);
      memcpy(&p.stop, &bad_stops[i], sizeof(p.stop));
      refused_schedule(f, &a, p, LFTP_API_ERR_INVALID_ARGUMENT, "stop");
   }
   // `at` is one run: nothing of `repeat`
   ApiScheduleParams p = at_time(1);
   p.delay_ms = 100;
   refused_schedule(f, &a, p, LFTP_API_ERR_INVALID_ARGUMENT, "delay_ms");
   p = at_time(1);
   p.max_count = 1;
   refused_schedule(f, &a, p, LFTP_API_ERR_INVALID_ARGUMENT, "max_count");
   p = at_time(1);
   p.stop = API_REPEAT_UNTIL_OK;
   refused_schedule(f, &a, p, LFTP_API_ERR_INVALID_ARGUMENT, "stop");

   // the action is refused as a direct start refuses it
   refused_schedule(f, 0, every(100), LFTP_API_ERR_INVALID_ARGUMENT, "action");
   const char *path = "f1";
   lftp_api_action_t rm;
   rm_action(rm, "no-such-session", &path, 1);
   ApiJobInfo job;
   const ApiStatus want = f.jobs.StartJob(&rm, &job);
   CHECK(!want.ok());
   ApiScheduleInfo info;
   expect_same(f.jobs.CreateSchedule(&rm, every(100), &info), want, "schedule");
   a.session_id = f.sid;
   refused_schedule(f, &a, every(100), LFTP_API_ERR_INVALID_ARGUMENT, "session_id");
   a.session_id = 0;

   // the extremes are accepted and nothing overflows
   xstring far, shortest, longest, id;
   sleep_schedule(f, 0, at_time(most), far);
   CHECK(schedule(f, far).next_run_ms == most * 1000);
   CHECK(f.jobs.NextWaitMs() == 60000);
   f.jobs.Tick();
   CHECK(schedule(f, far).runs == 0 && job_count(f) == 0);
   sleep_schedule(f, 0, every(100), shortest);
   sleep_schedule(f, 0, every(365 * day, LONG_MAX, API_REPEAT_WHILE_OK), longest);
   ApiScheduleParams last = every(100);
   last.at_sec = most;
   sleep_schedule(f, 0, last, id);
   f.jobs.Tick();
   CHECK(schedule(f, longest).runs == 1 && schedule(f, longest).next_run_ms == f.clock.wall + 365 * day);
   CHECK(schedule(f, id).runs == 0);
}

static void test_schedules_are_created_listed_and_deleted()
{
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   CHECK(schedule_count(f) == 0 && f.jobs.NextWaitMs() == -1);
   const char *path = "f1";
   lftp_api_action_t a;
   rm_action(a, f.sid, &path, 1);
   ApiScheduleInfo info;
   CHECK(f.jobs.CreateSchedule(&a, every(5000, 3, API_REPEAT_UNTIL_OK), &info).ok());
   CHECK(!strcmp(info.id, "sched-1") && !strcmp(info.type, "fs.rm") && !strcmp(info.label, "rm \"f1\""));
   CHECK(!strcmp(info.session_id, f.sid) && info.params.repeat && info.params.at_sec == 0);
   CHECK(info.params.delay_ms == 5000 && info.params.max_count == 3 && info.params.stop == API_REPEAT_UNTIL_OK);
   CHECK(info.runs == 0 && !*S(info.last_job_id) && info.last_state == -1 && !info.ended);
   CHECK(info.next_run_ms == f.clock.wall);
   // nothing starts before the next tick
   CHECK(job_count(f) == 0 && f.Operations() == 0 && exists(f.a, "f1") && f.jobs.NextWaitMs() == 0);
   expect_events(f, "");

   // the parameters and the id may be read from the output
   const long long at = f.clock.wall / 1000 + 30;
   info.params = at_time(at);
   CHECK(f.jobs.CreateSchedule(&a, info.params, &info).ok());
   CHECK(!strcmp(info.id, "sched-2") && !info.params.repeat && info.params.at_sec == at);
   CHECK(info.next_run_ms == at * 1000);
   CHECK(f.jobs.GetSchedule(info.id, &info).ok() && !strcmp(info.id, "sched-2"));

   xarray_p<ApiScheduleInfo> &list = schedule_list();
   CHECK(f.jobs.ListSchedules(list).ok() && list.count() == 2);
   CHECK(!strcmp(list[0]->id, "sched-1") && !strcmp(list[1]->id, "sched-2"));

   expect_error(f.jobs.GetSchedule("sched-9", &info), LFTP_API_ERR_NOT_FOUND, "schedule_id");
   expect_error(f.jobs.DeleteSchedule("sched-9"), LFTP_API_ERR_NOT_FOUND, "schedule_id");
   expect_error(f.jobs.DeleteSchedule(""), LFTP_API_ERR_INVALID_ARGUMENT, "schedule_id");
   expect_error(f.jobs.DeleteSchedule(0), LFTP_API_ERR_INVALID_ARGUMENT, "schedule_id");
   expect_error(f.jobs.GetSchedule(0, &info), LFTP_API_ERR_INVALID_ARGUMENT, "schedule_id");
   CHECK(f.jobs.GetSchedule("sched-1", 0).code == LFTP_API_ERR_INVALID_ARGUMENT);

   CHECK(f.jobs.DeleteSchedule(list[1]->id).ok() && schedule_count(f) == 1);
   xstring id;
   sleep_schedule(f, 0, every(100), id);
   CHECK(!strcmp(id, "sched-3"));
   CHECK(f.jobs.DeleteSchedule("sched-1").ok() && f.jobs.DeleteSchedule(id).ok());
   f.jobs.Tick();
   CHECK(job_count(f) == 0 && schedule_count(f) == 0 && f.jobs.NextWaitMs() == -1);
}

static void test_at_follows_the_wall_clock()
{
   JobFx f;
   CHECK(f.events.Enable(API_EVENT_ALL).ok());
   const long long now = f.clock.wall / 1000;
   // a time in the past, and the epoch
   xstring past, epoch;
   rm_schedule(f, "f1", at_time(now - 100), past);
   sleep_schedule(f, 0, at_time(0), epoch);
   CHECK(schedule(f, past).next_run_ms == (now - 100) * 1000 && f.jobs.NextWaitMs() == 0);
   f.jobs.Tick();
   const ApiScheduleInfo &started = schedule(f, past);
   CHECK(started.runs == 1 && started.next_run_ms == -1 && !started.ended);
   CHECK(!strcmp(started.last_job_id, "job-1") && started.last_state == LFTP_API_JOB_RUNNING);
   CHECK(!strcmp(f.Job("job-1").schedule_id, past) && !strcmp(f.Job("job-1").session_id, f.sid));
   expect_over(f, epoch, 1, LFTP_API_JOB_DONE);
   (void)wait_run(f, past, 1);
   expect_over(f, past, 1, LFTP_API_JOB_DONE);
   CHECK(!exists(f.a, "f1") && f.jobs.NextWaitMs() == -1);
   expect_no_more_runs(f, past, 1);
   advance(f, -86400000);        // back again, and further
   f.clock.wall -= 86400000;
   f.Pump(3);
   CHECK(schedule(f, past).runs == 1);

   // the future: a wake-up at least every minute, and the clock set forward
   xstring ahead;
   sleep_schedule(f, 0, at_time(f.clock.wall / 1000 + 100000), ahead);
   CHECK(f.jobs.NextWaitMs() == 60000);
   f.jobs.Tick();
   CHECK(schedule(f, ahead).runs == 0);
   f.clock.wall += 100000000;
   CHECK(f.jobs.NextWaitMs() == 0);
   f.jobs.Tick();
   expect_over(f, ahead, 1, LFTP_API_JOB_DONE);

   // the clock set back delays it, and the monotonic clock has no say
   xstring later;
   const long long at = f.clock.wall / 1000 + 10;
   sleep_schedule(f, 0, at_time(at), later);
   f.clock.wall = at * 1000 - 10000;
   CHECK(f.jobs.NextWaitMs() == 10000);
   f.clock.wall -= 3600000;
   f.clock.mono += 100000000;
   f.jobs.Tick();
   CHECK(schedule(f, later).runs == 0 && f.jobs.NextWaitMs() == 60000);
   CHECK(schedule(f, later).next_run_ms == at * 1000);
   f.clock.wall = at * 1000 - 1;
   f.jobs.Tick();
   CHECK(schedule(f, later).runs == 0 && f.jobs.NextWaitMs() == 1);
   f.clock.wall = at * 1000;
   f.jobs.Tick();
   expect_over(f, later, 1, LFTP_API_JOB_DONE);
}

static void test_repeat_waits_from_the_end_of_a_run()
{
   JobFx f;
   xstring id;
   sleep_schedule(f, 1000, every(100), id);
   f.jobs.Tick();
   CHECK(schedule(f, id).runs == 1 && schedule(f, id).next_run_ms == -1);
   advance(f, 500);              // the delay is over, the run is not
   f.jobs.Tick();
   CHECK(schedule(f, id).runs == 1 && job_count(f) == 1);
   advance(f, 500);
   f.jobs.Tick();
   CHECK(schedule(f, id).runs == 1 && schedule(f, id).last_state == LFTP_API_JOB_DONE);
   CHECK(schedule(f, id).next_run_ms == f.clock.wall + 100 && f.jobs.NextWaitMs() == 100);
   f.clock.mono += 99;
   f.jobs.Tick();
   CHECK(schedule(f, id).runs == 1 && f.jobs.NextWaitMs() == 1);
   // the wall clock has no say
   f.clock.wall += 100000000;
   f.jobs.Tick();
   CHECK(schedule(f, id).runs == 1);
   f.clock.wall -= 200000000;
   f.clock.mono += 1;
   f.jobs.Tick();
   CHECK(schedule(f, id).runs == 2 && job_count(f) == 2);

   // a suspended run holds the schedule
   xstring run;
   run.set(S(schedule(f, id).last_job_id));
   CHECK(f.jobs.SuspendJob(run).ok());
   advance(f, 100000);
   f.jobs.Tick();
   CHECK(schedule(f, id).runs == 2 && schedule(f, id).last_state == LFTP_API_JOB_SUSPENDED);
   CHECK(schedule(f, id).next_run_ms == -1 && f.jobs.NextWaitMs() == -1);
   CHECK(f.jobs.ResumeJob(run).ok());
   advance(f, 1000);
   f.jobs.Tick();
   CHECK(schedule(f, id).last_state == LFTP_API_JOB_DONE && schedule(f, id).runs == 2);
   advance(f, 100);
   f.jobs.Tick();
   CHECK(schedule(f, id).runs == 3);
   CHECK(f.jobs.DeleteSchedule(id).ok());
}

static void test_repeat_count_and_first_time()
{
   JobFx f;
   xstring id;
   sleep_schedule(f, 0, every(100, 3), id);
   for(long n = 1; n <= 3; n++) {
      f.jobs.Tick();
      CHECK(schedule(f, id).runs == n && schedule(f, id).ended == (n == 3));
      f.jobs.Tick();             // no second run in the same moment
      CHECK(schedule(f, id).runs == n);
      advance(f, 100);
   }
   expect_over(f, id, 3, LFTP_API_JOB_DONE);
   expect_no_more_runs(f, id, 3);

   // the last run has to end first
   xstring two;
   sleep_schedule(f, 50, every(100, 1), two);
   f.jobs.Tick();
   CHECK(schedule(f, two).runs == 1 && !schedule(f, two).ended);
   advance(f, 50);
   f.jobs.Tick();
   expect_over(f, two, 1, LFTP_API_JOB_DONE);

   // a first run at a given time, the others by the delay
   ApiScheduleParams p = every(100, 2);
   p.at_sec = f.clock.wall / 1000 + 5;
   xstring timed;
   sleep_schedule(f, 0, p, timed);
   CHECK(schedule(f, timed).next_run_ms == p.at_sec * 1000);
   f.clock.mono += 100000;
   f.jobs.Tick();
   CHECK(schedule(f, timed).runs == 0);
   f.clock.wall = p.at_sec * 1000;
   f.jobs.Tick();
   CHECK(schedule(f, timed).runs == 1);
   f.clock.wall -= 100000000;
   f.clock.mono += 100;
   f.jobs.Tick();
   expect_over(f, timed, 2, LFTP_API_JOB_DONE);
}

static void test_stop_rules()
{
   const ApiRepeatStop stops[] = { API_REPEAT_ALWAYS, API_REPEAT_UNTIL_OK, API_REPEAT_WHILE_OK };
   for(int s = 0; s < 3; s++) {
      for(int fails = 0; fails < 2; fails++) {
         JobFx f;
         xstring id;
         rm_schedule(f, fails ? "nothing" : "f1", every(100, 0, stops[s]), id);
         const ApiScheduleInfo &r = wait_run(f, id, 1);
         CHECK(r.last_state == (fails ? LFTP_API_JOB_FAILED : LFTP_API_JOB_DONE));
         const bool ends = stops[s] == (fails ? API_REPEAT_WHILE_OK : API_REPEAT_UNTIL_OK);
         CHECK(r.ended == ends);
         advance(f, 100);
         f.jobs.Tick();
         CHECK(schedule(f, id).runs == (ends ? 1 : 2));
      }
   }
   // until a run is DONE
   JobFx f;
   xstring until, whilst;
   rm_schedule(f, "later", every(100, 0, API_REPEAT_UNTIL_OK), until);
   rm_schedule(f, "f1", every(100, 0, API_REPEAT_WHILE_OK), whilst);
   CHECK(wait_run(f, until, 1).last_state == LFTP_API_JOB_FAILED);
   CHECK(wait_run(f, whilst, 1).last_state == LFTP_API_JOB_DONE);
   write_file(f.a, "later");
   advance(f, 100);
   CHECK(wait_run(f, until, 2).last_state == LFTP_API_JOB_DONE);
   CHECK(wait_run(f, whilst, 2).last_state == LFTP_API_JOB_FAILED);
   expect_over(f, until, 2, LFTP_API_JOB_DONE);
   expect_over(f, whilst, 2, LFTP_API_JOB_FAILED);
}

static void test_a_cancelled_run_ends_the_schedule()
{
   const ApiRepeatStop stops[] = { API_REPEAT_ALWAYS, API_REPEAT_UNTIL_OK, API_REPEAT_WHILE_OK };
   for(int s = 0; s < 3; s++) {
      for(int what = 0; what < 3; what++) {    // running, suspended, waiting
         JobFx f;
         if(what == 2)
            f.Fill();
         xstring id;
         rm_schedule(f, "f1", every(100, 0, stops[s]), id);
         f.jobs.Tick();
         const xstring &run = xstring::get_tmp(S(schedule(f, id).last_job_id));
         if(what == 1)
            CHECK(f.jobs.SuspendJob(run).ok());
         CHECK(schedule(f, id).last_state
               == (what == 0 ? LFTP_API_JOB_RUNNING : what == 1 ? LFTP_API_JOB_SUSPENDED : LFTP_API_JOB_WAITING));
         CHECK(f.jobs.KillJob(S(schedule(f, id).last_job_id)).ok());
         expect_over(f, id, 1, LFTP_API_JOB_CANCELLED);
         expect_no_more_runs(f, id, 1);
         CHECK(f.jobs.NextWaitMs() == -1);
      }
   }
   JobFx f;
   xstring id;
   sleep_schedule(f, 1000, at_time(0), id);
   f.jobs.Tick();
   CHECK(f.jobs.KillJob("job-1").ok());
   expect_over(f, id, 1, LFTP_API_JOB_CANCELLED);
}

enum ScheduleStop { STOP_DELETE, STOP_KILL, STOP_RELEASE, STOP_END };
enum ScheduleMoment { BEFORE_THE_START, RIGHT_AFTER_THE_START, BEFORE_THE_END_IS_SEEN, MOMENT_END };

// The schedule deleted, its run killed or its session released at the very step
// in which a run starts or ends.
static void test_a_schedule_stopped_in_the_step_of_a_start_or_end()
{
   for(int what = 0; what < STOP_END; what++) {
      for(int when = 0; when < MOMENT_END; when++) {
         if(what == STOP_KILL && when == BEFORE_THE_START)
            continue;            // there is no run to kill
         JobFx f;
         CHECK(f.events.Enable(API_EVENT_ALL).ok());
         xstring id;
         rm_schedule(f, "f1", every(100), id);
         if(when != BEFORE_THE_START)
            f.jobs.Tick();
         if(when == BEFORE_THE_END_IS_SEEN)
            end_operation(f, "job-1");
         if(what == STOP_DELETE)
            CHECK(f.jobs.DeleteSchedule(id).ok());
         else if(what == STOP_KILL && when == BEFORE_THE_END_IS_SEEN)
            CHECK(f.jobs.KillJob("job-1").code == LFTP_API_ERR_CONFLICT);
         else if(what == STOP_KILL)
            CHECK(f.jobs.KillJob("job-1").ok());
         else
            f.jobs.ReleaseSession(f.sid);
         f.Pump(3);
         if(when == BEFORE_THE_START) {
            CHECK(job_count(f) == 0 && f.Operations() == 0 && exists(f.a, "f1"));
         } else {
            // a deleted schedule's run goes on; a killed or released one does not
            const bool cancelled = what != STOP_DELETE && when == RIGHT_AFTER_THE_START;
            CHECK(f.Wait("job-1").state == (cancelled ? LFTP_API_JOB_CANCELLED : LFTP_API_JOB_DONE));
            CHECK(!strcmp(f.Job("job-1").schedule_id, id));
         }
         if(what == STOP_KILL && when == BEFORE_THE_END_IS_SEEN) {
            // the run was over: nothing was cancelled, the schedule goes on
            CHECK(!schedule(f, id).ended);
            advance(f, 100);
            f.jobs.Tick();
            CHECK(schedule(f, id).runs == 2);
            continue;
         }
         advance(f, 100000);
         f.Pump(3);
         CHECK(job_count(f) == (when == BEFORE_THE_START ? 0 : 1) && f.Operations() == 0);
         if(what == STOP_DELETE)
            CHECK(schedule_count(f) == 0);
         else
            CHECK(schedule(f, id).ended);
      }
   }
}

static void test_deleting_a_schedule()
{
   JobFx f;
   // a suspended run stays and goes on
   xstring suspended;
   rm_schedule(f, "f1", every(100), suspended);
   f.jobs.Tick();
   CHECK(f.jobs.SuspendJob("job-1").ok());
   CHECK(f.jobs.DeleteSchedule(suspended).ok());
   CHECK(f.State("job-1") == LFTP_API_JOB_SUSPENDED && !strcmp(f.Job("job-1").schedule_id, suspended));
   CHECK(f.jobs.ResumeJob("job-1").ok());
   CHECK(f.Wait("job-1").state == LFTP_API_JOB_DONE && !exists(f.a, "f1"));
   // a waiting run is cancelled
   f.Fill();
   xstring waiting;
   rm_schedule(f, "f2", at_time(0), waiting);
   f.jobs.Tick();
   CHECK(f.State("job-2") == LFTP_API_JOB_WAITING);
   CHECK(f.jobs.DeleteSchedule(waiting).ok());
   CHECK(f.State("job-2") == LFTP_API_JOB_CANCELLED && !strcmp(f.Job("job-2").schedule_id, waiting));
   f.Pump(3);
   CHECK(exists(f.a, "f2") && job_count(f) == 2 && f.jobs.NextWaitMs() == -1);
}

static void test_a_schedule_run_waits_like_a_direct_job()
{
   {
      JobFx f;
      xstring ops[16], id;
      f.Fill(ops);
      rm_schedule(f, "f1", every(100), id);
      for(int i = 0; i < 3; i++) {
         f.jobs.Tick();
         advance(f, 1000);
      }
      CHECK(schedule(f, id).runs == 1 && job_count(f) == 1);
      CHECK(schedule(f, id).last_state == LFTP_API_JOB_WAITING && schedule(f, id).next_run_ms == -1);
      CHECK(f.jobs.NextWaitMs() == 100);
      // a newer direct job does not overtake it
      xstring direct;
      f.Rm("f2", direct);
      CHECK(f.State(direct) == LFTP_API_JOB_WAITING);
      CHECK(f.fs.CancelOperation(ops[0]).ok());
      f.jobs.Tick();
      CHECK(schedule(f, id).last_state == LFTP_API_JOB_RUNNING && f.State(direct) == LFTP_API_JOB_WAITING);
   }
   // at the limit on jobs there is no run yet, and it is not lost
   JobQueueService::Limits limits;
   limits.live_jobs = 1;
   JobFx f(limits);
   xstring holder, a, b;
   f.Sleep(100000, holder);
   sleep_schedule(f, 50, every(100), a);
   sleep_schedule(f, 50, every(100), b);
   f.jobs.Tick();
   CHECK(schedule(f, a).runs == 0 && schedule(f, b).runs == 0 && job_count(f) == 1);
   CHECK(schedule(f, a).next_run_ms == -1 && f.jobs.NextWaitMs() == 100);
   CHECK(f.jobs.KillJob(holder).ok());
   f.jobs.Tick();
   CHECK(schedule(f, a).runs == 1 && schedule(f, b).runs == 0);
   // the run's end is recorded, and the place is taken again before any step
   advance(f, 50);
   CHECK(f.jobs.SuspendJob(S(schedule(f, a).last_job_id)).code == LFTP_API_ERR_CONFLICT);
   f.Sleep(100000, holder);
   advance(f, 100);
   f.jobs.Tick();
   CHECK(schedule(f, a).runs == 1 && schedule(f, b).runs == 0);
   // the one that waited longest is next, not the first one again
   CHECK(f.jobs.KillJob(holder).ok());
   f.jobs.Tick();
   CHECK(schedule(f, a).runs == 1 && schedule(f, b).runs == 1);
}

static void test_every_run_checks_again()
{
   JobFx f;
   xstring id;
   rm_schedule(f, "f1", every(100), id);
   f.Cd("d");                    // the directory is the one of the creation
   CHECK(wait_run(f, id, 1).last_state == LFTP_API_JOB_DONE && !exists(f.a, "f1"));
   write_file(f.a, "f1");
   CHECK(f.policy.ClearAllowedLocalDirs().ok());
   advance(f, 100);
   CHECK(wait_run(f, id, 2).last_state == LFTP_API_JOB_FAILED && !schedule(f, id).ended);
   CHECK(f.Job("job-2").error_code == LFTP_API_ERR_POLICY_DENIED && exists(f.a, "f1"));
   CHECK(f.policy.AddAllowedLocalDir(f.root).ok());
   advance(f, 100);
   CHECK(wait_run(f, id, 3).last_state == LFTP_API_JOB_DONE && !exists(f.a, "f1"));
}

// The remembered directory is removed, or a link takes its place: the run fails,
// nothing is deleted elsewhere and the schedule goes on.
static void test_a_run_whose_directory_is_gone_or_a_link()
{
   JobFx f;
   xstring dir, file, id;
   join_path(dir, f.a, "gone");
   join_path(file, f.a, "gone/f1");
   CHECK(mkdir(dir, 0700) == 0);
   write_file(f.a, "gone/f1");
   f.Cd("gone");
   rm_schedule(f, "f1", every(100), id);
   CHECK(wait_run(f, id, 1).last_state == LFTP_API_JOB_DONE && !exists(f.a, "gone/f1"));

   CHECK(rmdir(dir) == 0);
   advance(f, 100);
   CHECK(wait_run(f, id, 2).last_state == LFTP_API_JOB_FAILED && !schedule(f, id).ended);
   CHECK(exists(f.a, "f1") && exists(f.b, "f1"));

   // to a directory that the policy allows, and to the one the session began in
   const xstring *const targets[] = { &f.b, &f.a };
   long runs = 2;
   for(int i = 0; i < 2; i++) {
      CHECK(symlink(targets[i]->get(), dir) == 0);
      advance(f, 100);
      CHECK(wait_run(f, id, ++runs).last_state == LFTP_API_JOB_FAILED && !schedule(f, id).ended);
      CHECK(exists(f.a, "f1") && exists(f.b, "f1"));
      CHECK(unlink(dir) == 0);
   }

   CHECK(mkdir(dir, 0700) == 0);
   write_file(f.a, "gone/f1");
   advance(f, 100);
   CHECK(wait_run(f, id, ++runs).last_state == LFTP_API_JOB_DONE && !exists(f.a, "gone/f1"));
}

static void test_a_schedule_keeps_ten_records()
{
   JobFx f;
   xstring direct, one, other, last;
   f.Sleep(0, direct);
   sleep_schedule(f, 0, every(100), one);
   sleep_schedule(f, 0, every(100, 3), other);
   for(int i = 0; i < 25; i++) {
      f.jobs.Tick();
      advance(f, 100);
   }
   CHECK(schedule(f, one).runs == 25 && records_of(f, one) == 10 && records_of(f, other) == 3);
   CHECK(f.State(direct) == LFTP_API_JOB_DONE && job_count(f) == 14);
   // the newest ones
   last.set(S(schedule(f, one).last_job_id));
   xarray_p<ApiJobInfo> &list = job_list();
   CHECK(f.jobs.ListJobs(0, 0, list).ok());
   CHECK(!strcmp(list[list.count() - 1]->id, last));
   ApiJobInfo info;
   CHECK(f.jobs.GetJob("job-2", &info).code == LFTP_API_ERR_NOT_FOUND);
   // the record may be gone, its name stays
   CHECK(f.jobs.ReleaseJob(last).ok());
   CHECK(!strcmp(schedule(f, one).last_job_id, last) && schedule(f, one).last_state == LFTP_API_JOB_DONE);
   CHECK(records_of(f, one) == 9);
   CHECK(f.jobs.DeleteSchedule(one).ok());
   CHECK(records_of(f, one) == 9);
   for(int i = 0; i < 3; i++) {
      f.jobs.Tick();
      advance(f, 100);
   }
   CHECK(records_of(f, one) == 9);
}

static void test_ended_schedules_stay_until_room_is_needed()
{
   JobQueueService::Limits limits;
   limits.schedules = 3;
   JobFx f(limits);
   const long long now = f.clock.wall / 1000;
   xstring a, b, c, d, e, g;
   sleep_schedule(f, 0, at_time(now + 2), a);
   sleep_schedule(f, 0, at_time(now + 1), b);
   sleep_schedule(f, 0, at_time(now + 3), c);
   lftp_api_action_t act;
   sleep_action(act, 0);
   refused_schedule(f, &act, every(100), LFTP_API_ERR_RATE_LIMITED, "action");
   for(int i = 0; i < 3; i++) {   // b, a, c end in this order
      advance(f, 1000);
      f.jobs.Tick();
   }
   CHECK(schedule(f, a).ended && schedule(f, b).ended && schedule(f, c).ended && schedule_count(f) == 3);
   // a refused call drops nothing
   refused_schedule(f, &act, every(1), LFTP_API_ERR_INVALID_ARGUMENT, "delay_ms");
   CHECK(schedule_count(f) == 3);
   sleep_schedule(f, 0, every(100), d);
   ApiScheduleInfo info;
   CHECK(f.jobs.GetSchedule(b, &info).code == LFTP_API_ERR_NOT_FOUND);
   CHECK(schedule_count(f) == 3 && records_of(f, b) == 1);
   sleep_schedule(f, 0, every(100), e);
   CHECK(f.jobs.GetSchedule(a, &info).code == LFTP_API_ERR_NOT_FOUND && schedule(f, c).ended);
   sleep_schedule(f, 0, every(100), g);
   CHECK(f.jobs.GetSchedule(c, &info).code == LFTP_API_ERR_NOT_FOUND);
   refused_schedule(f, &act, every(100), LFTP_API_ERR_RATE_LIMITED, "action");
}

static void test_a_schedule_holds_its_parameters_once()
{
   ActionFx probe;
   const char *path = "f1";
   lftp_api_action_t a;
   rm_action(a, probe.sid, &path, 1);
   const long long one = param_bytes(probe, a);
   JobQueueService::Limits limits;
   limits.param_bytes = one + one / 2;
   for(int how = 0; how < 3; how++) {
      JobFx f(limits);
      rm_action(a, f.sid, &path, 1);
      CHECK(param_bytes(f, a) <= limits.param_bytes && 2 * param_bytes(f, a) > limits.param_bytes);
      xstring id;
      new_schedule(f, a, every(100, 3), id);
      ApiJobInfo job;
      refused_schedule(f, &a, every(100), LFTP_API_ERR_PAYLOAD_TOO_LARGE, "params");
      CHECK(f.jobs.StartJob(&a, &job).code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
      if(how == 0) {             // by its last run
         for(long n = 1; n <= 3; n++) {
            (void)wait_run(f, id, n);
            if(n < 3)
               CHECK(f.jobs.StartJob(&a, &job).code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
            advance(f, 100);
         }
         CHECK(schedule(f, id).ended);
      } else if(how == 1) {      // deleted: the run that goes on holds them
         f.jobs.Tick();
         CHECK(f.jobs.DeleteSchedule(id).ok());
         CHECK(f.jobs.StartJob(&a, &job).code == LFTP_API_ERR_PAYLOAD_TOO_LARGE);
         CHECK(f.Wait("job-1").state == LFTP_API_JOB_DONE);
      } else {                   // its session released
         f.jobs.ReleaseSession(f.sid);
         CHECK(schedule(f, id).ended);
      }
      CHECK(f.jobs.StartJob(&a, &job).ok());
   }
}

static void test_release_session_ends_schedules()
{
   JobFx f;
   ApiSessionOpenParams p;
   xstring url;
   url.setf("file://%s", f.b.get());
   p.url_or_host.set(url);
   ApiSessionInfo other_info;
   CHECK(f.sessions.OpenSession(p, &other_info).ok());
   xstring other;
   other.set(S(other_info.session_id));

   xstring ahead, running, waiting, idle, theirs, sleeping;
   rm_schedule(f, "f2", at_time(f.clock.wall / 1000 + 100), ahead);
   rm_schedule(f, "nothing", every(100), idle);
   (void)wait_run(f, idle, 1);
   rm_schedule(f, "f1", every(100), running);
   f.jobs.Tick();
   xstring ops[16];
   f.Fill(ops);
   rm_schedule(f, "x.o", every(100), waiting);
   f.jobs.Tick();
   CHECK(schedule(f, waiting).last_state == LFTP_API_JOB_WAITING);
   rm_schedule(f, "f1", every(100), theirs, other);
   sleep_schedule(f, 0, every(100), sleeping);
   f.jobs.ReleaseSession(0);
   f.jobs.ReleaseSession("");
   f.jobs.ReleaseSession("nobody");
   CHECK(!schedule(f, ahead).ended && !schedule(f, idle).ended && !schedule(f, running).ended);
   f.jobs.ReleaseSession(f.sid);
   expect_over(f, ahead, 0, -1);
   expect_over(f, idle, 1, LFTP_API_JOB_FAILED);
   expect_over(f, running, 1, LFTP_API_JOB_CANCELLED);
   expect_over(f, waiting, 1, LFTP_API_JOB_CANCELLED);
   CHECK(!schedule(f, theirs).ended && !schedule(f, sleeping).ended);
   CHECK(wait_run(f, theirs, 1).last_state == LFTP_API_JOB_DONE && !exists(f.b, "f1"));
   advance(f, 200000);
   f.Pump(3);
   CHECK(exists(f.a, "f2") && exists(f.a, "x.o"));
   CHECK(schedule(f, ahead).runs == 0 && schedule(f, idle).runs == 1 && schedule(f, running).runs == 1);
   CHECK(schedule(f, theirs).runs == 2 && schedule(f, sleeping).runs == 2);
}

static void test_destroyed_with_schedules_in_every_state()
{
   {
      JobFx f;
      xstring ahead, over, idle, running, suspended, waiting, sleeping, released;
      rm_schedule(f, "f2", at_time(f.clock.wall / 1000 + 100), released);
      f.jobs.ReleaseSession(f.sid);
      CHECK(schedule(f, released).ended);
      rm_schedule(f, "f2", at_time(f.clock.wall / 1000 + 100), ahead);
      sleep_schedule(f, 0, at_time(0), over);
      sleep_schedule(f, 0, every(100), idle);
      sleep_schedule(f, 100000, every(100), sleeping);
      f.jobs.Tick();
      rm_schedule(f, "x.o", every(100), running);
      rm_schedule(f, "y.o", every(100), suspended);
      f.jobs.Tick();
      CHECK(f.jobs.SuspendJob(S(schedule(f, suspended).last_job_id)).ok());
      f.Fill();
      rm_schedule(f, "f1", every(100), waiting);
      f.jobs.Tick();
      CHECK(schedule(f, waiting).last_state == LFTP_API_JOB_WAITING);
      CHECK(schedule(f, running).last_state == LFTP_API_JOB_RUNNING);
   }
   // and before the operations of the service are gone
   ActionFx a;
   ApiEventBus events;
   {
      JobQueueService jobs(a.fs, a.sessions, events);
      const char *path = "f1";
      lftp_api_action_t act;
      rm_action(act, a.sid, &path, 1);
      ApiScheduleInfo info;
      CHECK(jobs.CreateSchedule(&act, every(100), &info).ok() && a.Operations() == 0);
      jobs.Tick();
      CHECK(a.Operations() == 1);
   }
   CHECK(a.Operations() == 0);
}

static void test_the_limit_of_schedules_with_the_shortest_delay()
{
   JobFx f;
   xstring id;
   for(int i = 0; i < 256; i++)
      sleep_schedule(f, 0, every(100), id);
   lftp_api_action_t a;
   sleep_action(a, 0);
   refused_schedule(f, &a, every(100), LFTP_API_ERR_RATE_LIMITED, "action");
   CHECK(!strcmp(id, "sched-256"));
   xarray_p<ApiScheduleInfo> &list = schedule_list();
   for(long round = 1; round <= 10; round++) {
      int ticks = 0;
      do {
         f.jobs.Tick();
         ticks++;
      } while(f.jobs.NextWaitMs() == 0 && ticks < 100);
      CHECK(ticks < 10 && f.jobs.NextWaitMs() == 100);
      CHECK(f.jobs.ListSchedules(list).ok());
      for(int i = 0; i < list.count(); i++)
         CHECK(list[i]->runs == round && list[i]->last_state == LFTP_API_JOB_DONE);
      advance(f, 100);
   }
   CHECK(job_count(f) == 1000);
}

// Over the limits the never started go first, then the runs of schedules, then
// the rest, and the newest of each of the three is never dropped.
static void expect_records(JobFx &f, const char *want)
{
   static xstring got;
   got.set("");
   xarray_p<ApiJobInfo> &list = job_list();
   CHECK(f.jobs.ListJobs(0, 10000, list).ok());
   for(int i = 0; i < list.count(); i++)
      got.appendf("%s%s", i ? " " : "", S(list[i]->id) + 4);
   if(!got.eq(want)) {
      (void)fprintf(stderr, "records \"%s\", wanted \"%s\"\n", got.get(), want);
      exit(1);
   }
}

static void cancel_an_item(JobFx &f, const char *q)
{
   xstring id;
   add_sleep(f, q, 0, id);
   CHECK(f.jobs.DeleteItem(id).ok());
   CHECK(f.State(id) == LFTP_API_JOB_CANCELLED);
}

static void test_runs_of_schedules_are_dropped_first()
{
   {
      JobQueueService::Limits limits;
      limits.finished_records = 4;
      JobFx f(limits);
      xstring direct, sched, q, id;
      f.Sleep(0, direct);                             // 1
      sleep_schedule(f, 0, every(100), sched);
      f.jobs.Tick();                                  // 2: a run
      advance(f, 100);
      f.jobs.Tick();                                  // 3: a run
      CHECK(f.jobs.DeleteSchedule(sched).ok());       // they stay runs
      f.Sleep(0, id);                                 // 4
      expect_records(f, "1 2 3 4");
      new_queue(f, q, 0, true);
      cancel_an_item(f, q);                           // 5: the newest never started
      expect_records(f, "1 3 4 5");
      cancel_an_item(f, q);                           // 6
      expect_records(f, "1 3 4 6");
      f.Sleep(0, id);                                 // 7: run 3 is the newest run
      expect_records(f, "3 4 6 7");
      f.Sleep(0, id);                                 // 8
      expect_records(f, "3 6 7 8");
   }
   // over the memory, which no record fits
   JobQueueService::Limits limits;
   limits.record_bytes = 1;
   JobFx f(limits);
   xstring sched, q, id;
   sleep_schedule(f, 0, every(100), sched);
   f.jobs.Tick();                                     // 1: a run alone stays
   expect_records(f, "1");
   advance(f, 100);
   f.jobs.Tick();                                     // 2
   expect_records(f, "2");
   new_queue(f, q, 0, true);
   cancel_an_item(f, q);                              // 3
   expect_records(f, "2 3");
   f.Sleep(0, id);                                    // 4
   expect_records(f, "2 3 4");
   advance(f, 100);
   f.jobs.Tick();                                     // 5: the run before it goes
   expect_records(f, "3 4 5");
   f.Sleep(0, id);                                    // 6
   expect_records(f, "3 5 6");
   cancel_an_item(f, q);                              // 7
   expect_records(f, "5 6 7");
}

// A run that has just ended can be read, although other records fill the limit.
static void test_the_newest_run_stays()
{
   JobQueueService::Limits limits;
   limits.finished_records = 3;
   JobFx f(limits);
   xstring direct, failing, sleeping, run;
   for(int i = 0; i < 3; i++)
      f.Sleep(0, direct);
   rm_schedule(f, "nothing", every(100), failing);
   CHECK(wait_run(f, failing, 1).last_state == LFTP_API_JOB_FAILED);
   run.set(S(schedule(f, failing).last_job_id));
   CHECK(f.State(run) == LFTP_API_JOB_FAILED && f.Job(run).error_code == LFTP_API_ERR_NOT_FOUND);
   xarray_p<ApiFsItemError> &errors = job_errors();
   CHECK(f.jobs.GetJobErrors(run, errors).ok() && errors.count() == 1);
   CHECK(!strcmp(S(errors[0]->path), "nothing"));
   // a run that has started and is killed
   sleep_schedule(f, 100000, every(100), sleeping);
   f.jobs.Tick();
   run.set(S(schedule(f, sleeping).last_job_id));
   CHECK(f.State(run) == LFTP_API_JOB_RUNNING);
   CHECK(f.jobs.KillJob(run).ok());
   CHECK(f.State(run) == LFTP_API_JOB_CANCELLED);
   // direct jobs that end later push each other out, not the run
   f.Sleep(0, direct);
   CHECK(f.State(run) == LFTP_API_JOB_CANCELLED && f.State(direct) == LFTP_API_JOB_DONE);
   CHECK(job_count(f) == 3);
}

// A turn of the direct jobs that only made a run, for lack of room for its
// operation, is used all the same: the next free place is a queue's.
static void test_a_waiting_run_uses_the_turn()
{
   JobQueueService::Limits limits;
   limits.live_jobs = 2;
   JobFx f(limits);
   xstring ops[16], holder, a, b, q, item;
   f.Fill(ops);
   f.Sleep(100000, holder);
   rm_schedule(f, "f1", every(100), a);
   rm_schedule(f, "f2", every(100), b);
   new_queue(f, q);
   add_sleep(f, q, 1000, item);
   f.jobs.Tick();                     // the run of `a` takes the last place and waits
   CHECK(schedule(f, a).runs == 1 && schedule(f, b).runs == 0);
   CHECK(f.State(item) == LFTP_API_JOB_WAITING);
   CHECK(f.jobs.KillJob(holder).ok());
   f.jobs.Tick();
   CHECK(f.State(item) == LFTP_API_JOB_RUNNING && schedule(f, b).runs == 0);
}

// At the limit on jobs the queues and the due schedules take the free places in
// turn: neither starves the other.
static void test_schedules_and_queues_share_the_free_places()
{
   JobQueueService::Limits limits;
   limits.live_jobs = 2;
   for(int items = 1; items <= 40; items += 39) {
      JobFx f(limits);
      xstring holder, a, b, q, first, id;
      f.Sleep(100000, holder);
      sleep_schedule(f, 150, every(100), a);
      sleep_schedule(f, 150, every(100), b);
      new_queue(f, q);
      add_sleep(f, q, 150, first);
      for(int i = 1; i < items; i++)
         add_sleep(f, q, 150, id);
      for(int i = 0; i < 40; i++) {
         f.jobs.Tick();
         advance(f, 50);
      }
      CHECK(f.State(first) == LFTP_API_JOB_DONE);
      CHECK(schedule(f, a).runs >= 2 && schedule(f, b).runs >= 2);
      ApiQueueInfo info;
      CHECK(f.jobs.GetQueue(q, &info).ok() && (items == 1 || info.waiting <= items - 4));
   }
}

// Direct jobs that the bound of a step leaves over are started by the next one,
// which is asked for at once.
static void test_direct_jobs_left_after_the_bound()
{
   JobFx f;
   xstring ops[16], first, last, id;
   f.Fill(ops);
   f.Rm("f1", first);
   for(int i = 0; i < 63; i++)
      f.Rm("f1", id);
   f.Rm("f1", last);
   CHECK(f.State(last) == LFTP_API_JOB_WAITING && f.jobs.NextWaitMs() == 100);
   // each is refused at its start, so it takes no place among the operations
   CHECK(f.policy.ClearAllowedLocalDirs().ok());
   CHECK(f.fs.CancelOperation(ops[0]).ok());
   f.jobs.Tick();
   CHECK(f.State(first) == LFTP_API_JOB_FAILED && f.State(last) == LFTP_API_JOB_WAITING);
   CHECK(f.jobs.NextWaitMs() == 0);
   f.jobs.Tick();
   CHECK(f.State(last) == LFTP_API_JOB_FAILED && f.jobs.NextWaitMs() == -1);
}

// ---- random operations against a model of the queues and schedules -----------
//
// The model repeats the rules by which jobs start, end and are dropped, so a job
// that runs twice or not at all, and a counter that is not given back, show. The
// client also takes operation slots and gives them back, so jobs and runs wait.

struct Model {
   enum { QUEUES = 4, SCHEDULES = 5, JOBS = 3000, DIRECT = QUEUES, KEPT = 10, OPERATIONS = 16 };
   struct Queue {
      bool used, frozen;
      int parallel, count;
      char id[24];
      int items[JOBS];
   };
   struct Job {
      lftp_api_job_state_t state;
      bool gone;                 // no record: released or dropped
      bool fs, run, unstarted;
      int queue;                 // -1: none, or it is gone
      int schedule;              // of a run whose schedule is there; else -1
      long long ms, end, left, bytes;
      long long start_ms;        // -1: not started
      long started, ended;       // places in the order of starts and of ends
      char queue_id[24];
   };
   struct Schedule {
      bool used, ended, fs;
      long max_count, runs, number;
      long since;                // place in the order of becoming idle, or of ending
      long long delay, due, ms, bytes;
      int run, last;             // jobs, -1: none
   };
   const JobQueueService::Limits limits;
   const FakeClock &clock;
   Queue q[QUEUES];
   Job j[JOBS];
   Schedule s[SCHEDULES];
   int jobs;
   long seq, schedules_made;
   int turns[QUEUES + 1], turn_count;
   int other;                    // running operations that are the client's own
   int first_new;                // the first job that the last step made
   long started_late;            // direct jobs and runs that a later step started

   Model(const JobQueueService::Limits &lim, const FakeClock &time)
      : limits(lim), clock(time), jobs(0), seq(0), schedules_made(0), turn_count(1),
        other(0), first_new(0), started_late(0)
   {
      memset(q, 0, sizeof(q));
      memset(j, 0, sizeof(j));
      memset(s, 0, sizeof(s));
      turns[0] = DIRECT;
   }
   static bool Active(const Job &k) { return k.state == LFTP_API_JOB_RUNNING || k.state == LFTP_API_JOB_SUSPENDED; }
   int Active(int slot) const
   {
      int n = 0;
      for(int i = 0; i < jobs; i++)
         n += j[i].queue == slot && Active(j[i]);
      return n;
   }
   bool Item(int i) const { return j[i].state == LFTP_API_JOB_WAITING && j[i].queue >= 0; }
   // A direct job or a run that waits.
   bool Pending(int i) const { return j[i].state == LFTP_API_JOB_WAITING && j[i].queue < 0; }
   int Live() const
   {
      int n = 0;
      for(int i = 0; i < jobs; i++)
         n += Active(j[i]) || Pending(i);
      return n;
   }
   // A suspended job holds its operation, which does not count.
   bool Room() const
   {
      int n = other;
      for(int i = 0; i < jobs; i++)
         n += j[i].fs && j[i].state == LFTP_API_JOB_RUNNING;
      return n < OPERATIONS;
   }
   bool FsPending() const
   {
      for(int i = 0; i < jobs; i++) {
         if(j[i].fs && Pending(i))
            return true;
      }
      return false;
   }
   static void Sooner(long long &wait, long long at)
   {
      if(wait < 0 || at < wait)
         wait = at;
   }
   // When a step has something to do without another call: a sleep ends, a
   // schedule is due, or in 100 ms a job, a run or a queue's head that waits is
   // tried again. -1: nothing waits or is due. (No step here meets its bound of
   // starts.)
   long long NextWaitMs() const
   {
      long long wait = -1;
      bool waiting = false;
      for(int i = 0; i < jobs; i++) {
         if(j[i].state == LFTP_API_JOB_RUNNING && !j[i].fs)
            Sooner(wait, j[i].end > clock.mono ? j[i].end - clock.mono : 0);
         waiting = waiting || Pending(i);
      }
      for(int i = 0; i < SCHEDULES; i++) {
         if(!s[i].used || s[i].ended || s[i].run >= 0)
            continue;
         const long long left = s[i].due > clock.mono ? s[i].due - clock.mono : 0;
         Sooner(wait, left == 0 && Live() >= limits.live_jobs ? 100 : left);
      }
      for(int i = 0; i < QUEUES; i++)
         waiting = waiting || (q[i].used && !q[i].frozen && q[i].count > 0 && Active(i) < q[i].parallel);
      if(waiting)
         Sooner(wait, 100);
      return wait;
   }
   long Queued() const
   {
      long n = 0;
      for(int i = 0; i < QUEUES; i++)
         n += q[i].used ? q[i].count : 0;
      return n;
   }
   long long ParamBytes() const
   {
      long long sum = 0;
      for(int i = 0; i < SCHEDULES; i++)
         sum += s[i].used && !s[i].ended ? s[i].bytes : 0;
      for(int i = 0; i < jobs; i++) {
         const Job &k = j[i];
         // a run holds its action only when its schedule no longer does
         if(!is_final(k.state) && (!k.run || k.schedule < 0 || s[k.schedule].ended))
            sum += k.bytes;
      }
      return sum;
   }
   // Actions that never end by themselves, as their operations are not stepped.
   int FsActions() const
   {
      int n = 0;
      for(int i = 0; i < jobs; i++)
         n += j[i].fs && !is_final(j[i].state);
      for(int i = 0; i < SCHEDULES; i++)
         n += s[i].used && !s[i].ended && s[i].fs;
      return n;
   }
   void Take(int slot, int job)
   {
      Queue &u = q[slot];
      int at = 0;
      while(u.items[at] != job)
         at++;
      u.count--;
      memmove(u.items + at, u.items + at + 1, (u.count - at) * sizeof(int));
   }
   void Put(int slot, int job, long position)
   {
      Queue &u = q[slot];
      const int at = position < 0 || position > u.count ? u.count : static_cast<int>(position);
      memmove(u.items + at + 1, u.items + at, (u.count - at) * sizeof(int));
      u.items[at] = job;
      u.count++;
      j[job].queue = slot;
      memcpy(j[job].queue_id, u.id, sizeof(u.id));
   }
   int NewJob(bool fs, long long ms, long long bytes)
   {
      CHECK(jobs < JOBS);
      Job &k = j[jobs];
      k.state = LFTP_API_JOB_WAITING;
      k.fs = fs;
      k.ms = ms;
      k.bytes = bytes;
      k.queue = k.schedule = -1;
      k.start_ms = -1;
      return jobs++;
   }
   void CreateQueue(int slot)
   {
      turns[turn_count++] = slot;
   }
   void DeleteQueue(int slot)
   {
      for(int i = 0; i < jobs; i++) {
         if(j[i].queue == slot && Active(j[i]))
            j[i].queue = -1;
      }
      while(q[slot].count > 0)
         End(q[slot].items[0], LFTP_API_JOB_CANCELLED);
      q[slot].used = false;
      Rotate(slot);
      turn_count--;
   }
   void Rotate(int who)
   {
      int at = 0;
      while(at < turn_count && turns[at] != who)
         at++;
      CHECK(at < turn_count && turn_count <= QUEUES + 1);
      memmove(turns + at, turns + at + 1, (turn_count - at - 1) * sizeof(int));
      turns[turn_count - 1] = who;
   }
   void Run(int i)
   {
      Job &k = j[i];
      if(k.queue >= 0 && k.state == LFTP_API_JOB_WAITING)
         Take(k.queue, i);
      k.state = LFTP_API_JOB_RUNNING;
      k.start_ms = clock.wall;
      k.started = ++seq;
      if(!k.fs) {
         k.end = clock.mono + k.ms;
         if(!k.ms)
            End(i, LFTP_API_JOB_DONE);
      }
   }
   // false: the job waits for an operation.
   bool Start(int i)
   {
      if(j[i].fs && !Room())
         return false;
      Run(i);
      return true;
   }
   void EndSchedule(Schedule &u)
   {
      u.ended = true;
      u.since = ++seq;
   }
   void End(int i, lftp_api_job_state_t state)
   {
      Job &k = j[i];
      if(k.queue >= 0 && k.state == LFTP_API_JOB_WAITING)
         Take(k.queue, i);
      k.unstarted = state == LFTP_API_JOB_CANCELLED && k.start_ms < 0;
      k.state = state;
      k.ended = ++seq;
      k.queue = -1;
      if(k.schedule < 0)
         return;
      Schedule &u = s[k.schedule];
      if(u.run != i)
         return;
      u.run = -1;
      if(u.ended)
         return;
      if(state == LFTP_API_JOB_CANCELLED || (u.max_count > 0 && u.runs >= u.max_count)) {
         EndSchedule(u);
         return;
      }
      u.due = clock.mono + u.delay;
      u.since = ++seq;
   }
   bool Expired(int i) const
   {
      return j[i].state == LFTP_API_JOB_RUNNING && !j[i].fs && clock.mono >= j[i].end;
   }
   bool MakeRun()
   {
      if(Live() >= limits.live_jobs)
         return false;
      int best = -1;
      for(int i = 0; i < SCHEDULES; i++) {
         if(s[i].used && !s[i].ended && s[i].run < 0 && clock.mono >= s[i].due
            && (best < 0 || s[i].since < s[best].since))
            best = i;
      }
      if(best < 0)
         return false;
      Schedule &u = s[best];
      const int i = NewJob(u.fs, u.ms, u.bytes);
      j[i].run = true;
      j[i].schedule = best;
      u.run = u.last = i;
      u.runs++;
      return true;
   }
   // A turn of the direct jobs: at most one run is made and one job from *next on
   // is started. A run that only waits uses the turn too.
   bool StartDirect(int *next)
   {
      const bool made = MakeRun();
      while(*next < jobs) {
         const int i = (*next)++;
         if(Pending(i) && Start(i)) {
            started_late += i < first_new;
            return true;
         }
      }
      return made;
   }
   void Tick()
   {
      // in the order in which they started
      for(;;) {
         int next = -1;
         for(int i = 0; i < jobs; i++) {
            if(Expired(i) && (next < 0 || j[i].started < j[next].started))
               next = i;
         }
         if(next < 0)
            break;
         End(next, LFTP_API_JOB_DONE);
      }
      int direct = 0;
      first_new = jobs;
      for(int starts = 0; starts < 64; starts++) {
         int served = -1;
         for(int t = 0; t < turn_count && served < 0; t++) {
            const int who = turns[t];
            if(who == DIRECT) {
               if(StartDirect(&direct))
                  served = who;
            } else if(!q[who].frozen && q[who].count > 0 && Active(who) < q[who].parallel
                      && Live() < limits.live_jobs && Start(q[who].items[0])) {
               served = who;
            }
         }
         if(served < 0)
            break;
         Rotate(served);
      }
   }
   // The oldest ended record of a group, and how many there are of it.
   int Oldest(int group, int *count) const
   {
      int best = -1;
      *count = 0;
      for(int i = 0; i < jobs; i++) {
         const Job &k = j[i];
         if(k.gone || !is_final(k.state) || (k.unstarted ? 0 : k.run ? 1 : 2) != group)
            continue;
         (*count)++;
         if(best < 0 || k.ended < j[best].ended)
            best = i;
      }
      return best;
   }
   void Trim()
   {
      for(int u = 0; u < SCHEDULES; u++) {
         for(;;) {
            int oldest = -1, count = 0;
            for(int i = 0; i < jobs; i++) {
               if(j[i].schedule != u || j[i].gone || !is_final(j[i].state))
                  continue;
               count++;
               if(oldest < 0 || j[i].ended < j[oldest].ended)
                  oldest = i;
            }
            if(count <= KEPT)
               break;
            j[oldest].gone = true;
         }
      }
      for(;;) {
         int never, runs, others;
         const int a = Oldest(0, &never), b = Oldest(1, &runs), c = Oldest(2, &others);
         const int all = never + runs + others;
         if(all <= limits.finished_records)
            break;
         const int victim = never > 1 ? a : runs > 1 ? b : others > 1 ? c : -1;
         if(victim < 0)
            break;
         j[victim].gone = true;
      }
   }
   // The schedules in order of creation: the next one after `number`, or -1.
   int After(long number) const
   {
      int best = -1;
      for(int i = 0; i < SCHEDULES; i++) {
         if(s[i].used && s[i].number > number && (best < 0 || s[i].number < s[best].number))
            best = i;
      }
      return best;
   }
   void ReleaseSession()
   {
      for(int i = After(0); i >= 0; i = After(s[i].number)) {
         if(!s[i].ended && s[i].fs)
            EndSchedule(s[i]);
      }
      for(int i = 0; i < jobs; i++) {
         if(j[i].fs && !is_final(j[i].state))
            End(i, LFTP_API_JOB_CANCELLED);
      }
   }
   void RemoveSchedule(int u)
   {
      const int run = s[u].run;
      for(int i = 0; i < jobs; i++) {
         if(j[i].schedule == u)
            j[i].schedule = -1;
      }
      s[u].used = false;
      // one that has not started is cancelled
      if(run >= 0 && j[run].state == LFTP_API_JOB_WAITING)
         End(run, LFTP_API_JOB_CANCELLED);
   }
};

static void check_against(JobFx &f, const Model &m, int step)
{
   int used = 0;
   for(int s = 0; s < Model::QUEUES; s++) {
      const Model::Queue &u = m.q[s];
      if(!u.used)
         continue;
      used++;
      ApiQueueInfo qi;
      CHECK(f.jobs.GetQueue(u.id, &qi).ok());
      xarray_p<ApiJobInfo> &list = job_list();
      CHECK(f.jobs.ListItems(u.id, 0, 10000, list).ok());
      bool same = qi.frozen == u.frozen && qi.parallel == u.parallel && qi.waiting == u.count
                  && qi.active == m.Active(s) && list.count() == u.count;
      for(int i = 0; same && i < u.count; i++) {
         xstring id;
         id.setf("job-%d", u.items[i] + 1);
         same = id.eq(S(list[i]->id));
      }
      if(!same) {
         (void)fprintf(stderr, "step %d: %s differs from the model\n", step, u.id);
         exit(1);
      }
   }
   xarray_p<ApiQueueInfo> &queues = queue_list();
   CHECK(f.jobs.ListQueues(queues).ok() && queues.count() == used);
   int records = 0;
   for(int i = 0; i < m.jobs; i++) {
      xstring id;
      id.setf("job-%d", i + 1);
      ApiJobInfo info;
      const ApiStatus st = f.jobs.GetJob(id, &info);
      if(m.j[i].gone) {
         if(st.code != LFTP_API_ERR_NOT_FOUND) {
            (void)fprintf(stderr, "step %d: %s is still there\n", step, id.get());
            exit(1);
         }
         continue;
      }
      records++;
      if(!st.ok() || info.state != m.j[i].state || strcmp(S(info.queue_id), m.j[i].queue_id) != 0
         || info.start_ms != m.j[i].start_ms) {
         (void)fprintf(stderr, "step %d: %s is %d/%d in \"%s\" from %lld, the model %d in \"%s\" from %lld\n",
                       step, id.get(), static_cast<int>(st.code), static_cast<int>(info.state), S(info.queue_id),
                       info.start_ms, static_cast<int>(m.j[i].state), m.j[i].queue_id, m.j[i].start_ms);
         exit(1);
      }
   }
   xarray_p<ApiJobInfo> &all = job_list();
   CHECK(f.jobs.ListJobs(0, 10000, all).ok() && all.count() == records);
   int schedules = 0;
   for(int i = 0; i < Model::SCHEDULES; i++) {
      const Model::Schedule &u = m.s[i];
      if(!u.used)
         continue;
      schedules++;
      xstring id, last;
      id.setf("sched-%ld", u.number);
      if(u.last >= 0)
         last.setf("job-%d", u.last + 1);
      else
         last.set("");
      ApiScheduleInfo info;
      const ApiStatus st = f.jobs.GetSchedule(id, &info);
      if(!st.ok() || info.ended != u.ended || info.runs != u.runs || !last.eq(S(info.last_job_id))) {
         (void)fprintf(stderr, "step %d: %s differs from the model: %ld runs, the model %ld\n", step, id.get(),
                       info.runs, u.runs);
         exit(1);
      }
   }
   CHECK(schedule_count(f) == schedules);
   if(f.jobs.NextWaitMs() != m.NextWaitMs()) {
      (void)fprintf(stderr, "step %d: the next wait is %ld ms, the model %lld\n", step, f.jobs.NextWaitMs(),
                    m.NextWaitMs());
      exit(1);
   }
}

// xorshift from the caller's state.
static int model_rnd(unsigned &x)
{
   x ^= x << 13;
   x ^= x >> 17;
   x ^= x << 5;
   return static_cast<int>(x >> 1);
}

static void end_other_operation(JobFx &f, const xstring *others, int &count)
{
   const char *op = others[--count];
   CHECK(f.fs.CancelOperation(op).ok() && f.fs.ReleaseOperation(op).ok());
}

static void random_against_model(const JobQueueService::Limits &limits, bool release_old, unsigned seed)
{
   unsigned x = seed;         // its own, so that other tests do not change the run
   JobFx f(limits);
   Model *model = new Model(limits, f.clock);
   Model &m = *model;
   const lftp_api_err_t ok = LFTP_API_OK, conflict = LFTP_API_ERR_CONFLICT, gone = LFTP_API_ERR_NOT_FOUND,
                        busy = LFTP_API_ERR_RATE_LIMITED, big = LFTP_API_ERR_PAYLOAD_TOO_LARGE;
   int started = 0, refused = 0, waited = 0, runs_waited = 0;
   xstring others[Model::OPERATIONS];
   for(int step = 0; step < 2500; step++) {
      // the client fills the operation slots, or ends some of its operations
      const int slots = model_rnd(x) % 100;
      if(slots < 12) {
         lftp_api_fs_list_params_t lp;
         memset(&lp, 0, sizeof(lp));
         lp.path = "";
         while(m.Room()) {
            ApiFsOperation op;
            CHECK(m.other < Model::OPERATIONS && f.fs.StartList(f.sid, lp, &op).ok());
            others[m.other++].set(S(op.op_id));
         }
      } else if(slots < 18) {
         for(int n = 1 + model_rnd(x) % 4; n > 0 && m.other > 0; n--)
            end_other_operation(f, others, m.other);
      }
      const int what = model_rnd(x) % 100;
      const int s = model_rnd(x) % Model::QUEUES;
      Model::Queue &u = m.q[s];
      const int i = m.jobs ? m.jobs - 1 - model_rnd(x) % (m.jobs < 12 ? m.jobs : 12) : 0;
      xstring id;
      id.setf("job-%d", i + 1);
      const char *qid = u.used ? u.id : "queue-999";
      const long position = model_rnd(x) % 4 == 0 ? -1 : model_rnd(x) % 8;
      // a new action: a sleep, or an rm whose session can be released
      const char *path = "f1";
      const long long ms = (model_rnd(x) % 4) * 10LL;
      const bool fs = model_rnd(x) % 4 == 0 && m.FsActions() < 10;
      lftp_api_action_t a;
      if(fs)
         rm_action(a, f.sid, &path, 1);
      else
         sleep_action(a, ms);
      const long long bytes = param_bytes(f, a);
      const bool fits = m.ParamBytes() + bytes <= limits.param_bytes;
      if(what < 8) {
         if(!u.used) {
            u.parallel = 1 + model_rnd(x) % 3;
            u.frozen = model_rnd(x) % 4 == 0;
            int queues = 0;
            for(int k = 0; k < Model::QUEUES; k++)
               queues += m.q[k].used;
            const bool room = queues < limits.queues;
            ApiQueueInfo qi;
            CHECK(f.jobs.CreateQueue("", u.parallel, u.frozen, &qi).code == (room ? ok : busy));
            if(room) {
               u.used = true;
               u.count = 0;
               (void)snprintf(u.id, sizeof(u.id), "%s", S(qi.id));
               m.CreateQueue(s);
            }
         }
      } else if(what < 11) {
         CHECK(f.jobs.DeleteQueue(qid).code == (u.used ? ok : gone));
         if(u.used)
            m.DeleteQueue(s);
      } else if(what < 35) {
         const lftp_api_err_t want = !u.used ? gone : m.Queued() >= limits.queue_items ? busy : fits ? ok : big;
         ApiJobInfo info;
         CHECK(f.jobs.AddItem(qid, &a, position, &info).code == want);
         refused += want == busy || want == big;
         if(want == ok)
            m.Put(s, m.NewJob(fs, ms, bytes), position);
      } else if(what < 75 && !m.jobs) {
         continue;
      } else if(what < 44) {
         const bool same = model_rnd(x) % 2 == 0;
         const bool is_item = !m.j[i].gone && m.Item(i);
         const lftp_api_err_t want = m.j[i].gone ? gone : !is_item ? conflict : !same && !u.used ? gone : ok;
         CHECK(f.jobs.MoveItem(id, same ? 0 : qid, position).code == want);
         if(want == ok) {
            const int to = same ? m.j[i].queue : s;
            m.Take(m.j[i].queue, i);
            m.Put(to, i, position);
         }
      } else if(what < 55) {
         const bool by_kill = what >= 50;
         lftp_api_err_t want = m.j[i].gone ? gone : m.Item(i) ? ok : conflict;
         if(by_kill && !m.j[i].gone && !m.Expired(i) && !is_final(m.j[i].state))
            want = ok;
         CHECK((by_kill ? f.jobs.KillJob(id) : f.jobs.DeleteItem(id)).code == want);
         if(by_kill && !m.j[i].gone && m.Expired(i))
            m.End(i, LFTP_API_JOB_DONE);
         else if(want == ok)
            m.End(i, LFTP_API_JOB_CANCELLED);
      } else if(what < 61) {
         const bool running = !m.j[i].gone && m.j[i].state == LFTP_API_JOB_RUNNING;
         const bool expired = running && m.Expired(i);
         CHECK(f.jobs.SuspendJob(id).code == (m.j[i].gone ? gone : running && !expired ? ok : conflict));
         if(expired)
            m.End(i, LFTP_API_JOB_DONE);
         else if(running) {
            m.j[i].state = LFTP_API_JOB_SUSPENDED;
            m.j[i].left = m.j[i].end - f.clock.mono;
         }
      } else if(what < 69) {
         const bool suspended = !m.j[i].gone && m.j[i].state == LFTP_API_JOB_SUSPENDED;
         const bool full = suspended && m.j[i].fs && !m.Room();
         CHECK(f.jobs.ResumeJob(id).code == (m.j[i].gone ? gone : !suspended ? conflict : full ? busy : ok));
         if(suspended && !full) {
            m.j[i].state = LFTP_API_JOB_RUNNING;
            m.j[i].end = f.clock.mono + m.j[i].left;
         }
      } else if(what < 73) {
         const bool final = !m.j[i].gone && is_final(m.j[i].state);
         CHECK(f.jobs.ReleaseJob(id).code == (m.j[i].gone ? gone : final ? ok : conflict));
         if(final)
            m.j[i].gone = true;
      } else if(what < 75) {
         f.jobs.ReleaseSession(f.sid);
         m.ReleaseSession();
      } else if(what < 77) {
         CHECK(f.jobs.FreezeQueue(qid).code == (u.used ? ok : gone));
         u.frozen = true;
      } else if(what < 81) {
         CHECK(f.jobs.StartQueue(qid).code == (u.used ? ok : gone));
         u.frozen = false;
      } else if(what < 83) {
         const int n = 1 + model_rnd(x) % 3;
         CHECK(f.jobs.SetParallel(qid, n).code == (u.used ? ok : gone));
         u.parallel = n;
      } else if(what < 86) {
         const lftp_api_err_t want = m.Live() >= limits.live_jobs ? busy : fits ? ok : big;
         ApiJobInfo info;
         const bool behind = fs && m.FsPending();
         CHECK(f.jobs.StartJob(&a, &info).code == want);
         if(want == ok) {
            const int made = m.NewJob(fs, ms, bytes);
            if(!behind)
               (void)m.Start(made);
         }
      } else if(what < 89) {
         // one draw a statement: the order of arguments differs between compilers
         const long long delay = 100 + 20 * (model_rnd(x) % 3);
         const long count = model_rnd(x) % 2 ? 0 : 1 + model_rnd(x) % 14;
         const ApiScheduleParams p = every(delay, count);
         int made = 0, oldest = -1;
         for(int k = 0; k < Model::SCHEDULES; k++) {
            made += m.s[k].used;
            if(m.s[k].used && m.s[k].ended && (oldest < 0 || m.s[k].since < m.s[oldest].since))
               oldest = k;
         }
         const bool full = made >= limits.schedules;
         const lftp_api_err_t want = !fits ? big : full && oldest < 0 ? busy : ok;
         ApiScheduleInfo info;
         CHECK(f.jobs.CreateSchedule(&a, p, &info).code == want);
         if(want == ok) {
            if(full)
               m.RemoveSchedule(oldest);
            int k = 0;
            while(m.s[k].used)
               k++;
            CHECK(k < Model::SCHEDULES);
            Model::Schedule &n = m.s[k];
            memset(&n, 0, sizeof(n));
            n.used = true;
            n.fs = fs;
            n.ms = ms;
            n.bytes = bytes;
            n.delay = p.delay_ms;
            n.max_count = p.max_count;
            n.number = ++m.schedules_made;
            n.run = n.last = -1;
            n.due = f.clock.mono;
            n.since = ++m.seq;
         }
      } else if(what < 90) {
         const int k = model_rnd(x) % Model::SCHEDULES;
         xstring name;
         name.setf("sched-%ld", m.s[k].used ? m.s[k].number : 999999);
         CHECK(f.jobs.DeleteSchedule(name).code == (m.s[k].used ? ok : gone));
         if(m.s[k].used)
            m.RemoveSchedule(k);
      } else {
         advance(f, model_rnd(x) % 40);
         const int before = m.jobs;
         f.jobs.Tick();
         m.Tick();
         started += m.jobs - before;
         for(int k = 0; k < m.jobs; k++) {
            waited += m.Pending(k) && !m.j[k].run;
            runs_waited += m.Pending(k) && m.j[k].run;
         }
      }
      m.Trim();
      // records over the limit go by themselves: release before that
      for(int k = 0; release_old && k < m.jobs - 500; k++) {
         if(!m.j[k].gone && is_final(m.j[k].state)) {
            xstring old;
            old.setf("job-%d", k + 1);
            CHECK(f.jobs.ReleaseJob(old).ok());
            m.j[k].gone = true;
         }
      }
      check_against(f, m, step);
      SMTask::CollectGarbage();
   }
   CHECK(m.jobs > 200 && started > 10 && m.schedules_made > 5);
   CHECK(release_old || refused > 0);
   CHECK(waited > 0 && runs_waited > 0 && m.started_late > 0);

   // everything is given back
   for(int k = 0; k < Model::SCHEDULES; k++) {
      xstring name;
      name.setf("sched-%ld", m.s[k].number);
      if(m.s[k].used)
         CHECK(f.jobs.DeleteSchedule(name).ok());
   }
   for(int k = 0; k < Model::QUEUES; k++) {
      if(m.q[k].used)
         CHECK(f.jobs.DeleteQueue(m.q[k].id).ok());
   }
   for(int k = 0; k < m.jobs; k++) {
      xstring name;
      name.setf("job-%d", k + 1);
      (void)f.jobs.KillJob(name);
   }
   while(m.other > 0)
      end_other_operation(f, others, m.other);
   CHECK(f.Operations() == 0);
   lftp_api_action_t a;
   sleep_action(a, 100000);
   const long long fit = limits.param_bytes / param_bytes(f, a);
   ApiJobInfo info;
   long n = 0;
   while(n <= limits.live_jobs && f.jobs.StartJob(&a, &info).ok()) {
      n++;
   }
   CHECK(n == (fit < limits.live_jobs ? fit : limits.live_jobs));
   f.jobs.ReleaseSession(f.sid);
   xarray_p<ApiJobInfo> &left = job_list();
   CHECK(f.jobs.ListJobs(0, 10000, left).ok());
   for(int k = 0; k < left.count(); k++)
      (void)f.jobs.KillJob(left[k]->id);
   xstring q;
   new_queue(f, q, 0, true);
   for(n = 0; n <= limits.queue_items && f.jobs.AddItem(q, &a, -1, &info).ok(); n++) {
   }
   CHECK(n == (fit < limits.queue_items ? fit : limits.queue_items));
   delete model;
}

static void test_random_operations_against_a_model()
{
   JobQueueService::Limits wide;
   wide.schedules = Model::SCHEDULES;     // as many as the model holds
   random_against_model(wide, true, 1001);

   // every limit is met: the parameters before the items in one, after them in the other
   lftp_api_action_t a;
   sleep_action(a, 100000);
   ActionFx probe;
   JobQueueService::Limits tight;
   tight.live_jobs = 3;
   tight.finished_records = 6;
   tight.queue_items = 20;
   tight.queues = 3;
   tight.schedules = 3;
   tight.param_bytes = 8 * param_bytes(probe, a);
   random_against_model(tight, false, 2002);
   JobQueueService::Limits narrow;
   narrow.live_jobs = 2;
   narrow.finished_records = 1;
   narrow.queue_items = 5;
   narrow.schedules = 5;
   random_against_model(narrow, false, 3003);
}

// ---- schedules in an ApiContext ----------------------------------------------

static const char *context_schedule(ContextFx &f, const char *sid, const ApiScheduleParams &p, xstring &id)
{
   const char *path = "r";
   lftp_api_action_t a;
   rm_action(a, sid, &path, 1);
   ApiScheduleInfo info;
   CHECK(f.ctx.Jobs().CreateSchedule(&a, p, &info).ok());
   id.set(S(info.id));
   return id;
}

static bool context_schedule_ended(ContextFx &f, const char *id)
{
   ApiScheduleInfo info;
   CHECK(f.ctx.Jobs().GetSchedule(id, &info).ok());
   return info.ended;
}

static void test_context_session_changes_end_schedules()
{
   for(int what = 0; what < 4; what++) {
      ContextFx f;
      xstring mine, theirs, ahead, other;
      // port 1: never reached, as nothing here steps
      f.Open("ftp://alice:pw@127.0.0.1:1", mine);
      f.Open("ftp://alice:pw@127.0.0.1:1", theirs);
      const long long later = LLONG_MAX / 1000;     // never
      context_schedule(f, mine, at_time(later), ahead);
      context_schedule(f, theirs, at_time(later), other);
      ApiSessionInfo info;
      // a refused call ends nothing
      CHECK(!f.ctx.LoginSession(mine, "", "x", false, &info).ok());
      CHECK(!context_schedule_ended(f, ahead));
      switch(what) {
      case 0: CHECK(f.ctx.LoginSession(mine, "bob", "other", false, &info).ok()); break;
      case 1: CHECK(f.ctx.AnonymousLoginSession(mine, false, &info).ok()); break;
      case 2: CHECK(f.ctx.LoginSession(mine, "bob", "other", true, &info).ok()); break;
      default: CHECK(f.ctx.CloseSession(mine, true).ok()); break;
      }
      CHECK(context_schedule_ended(f, ahead) && !context_schedule_ended(f, other));
   }
}

// The one test on the real clock.
static void test_context_runs_a_repeat_for_a_blocking_caller()
{
   ContextFx f;
   Timer far_timer(30);       // see test_context_wakes_a_blocking_caller()
   lftp_api_action_t a;
   sleep_action(a, 0);
   ApiScheduleInfo info;
   const long long t0 = real_ms();
   CHECK(f.ctx.Jobs().CreateSchedule(&a, every(100, 3), &info).ok());
   xstring id;
   id.set(S(info.id));
   int steps = 0;
   while(!info.ended && steps < 100000) {
      f.ctx.Step();
      steps++;
      CHECK(f.ctx.Jobs().GetSchedule(id, &info).ok());
      if(!info.ended)
         SMTask::Block();
   }
   const long long took = real_ms() - t0;
   CHECK(info.ended && info.runs == 3 && info.last_state == LFTP_API_JOB_DONE);
   CHECK(took >= 200 && took < 20000 && steps < 60);
}

// ---- Core jobs: type names, the walk over the job list, the text of `jobs` ----

#include "CatJob.h"
#include "ChmodJob.h"
#include "CmdExec.h"
#include "CopyJob.h"
#include "EditJob.h"
#include "FileSetOutput.h"
#include "FindJob.h"
#include "FindJobDu.h"
#include "GetJob.h"
#include "OutputJob.h"
#include "SysCmdJob.h"
#include "echoJob.h"
#include "mgetJob.h"
#include "mkdirJob.h"
#include "mmvJob.h"
#include "mvJob.h"
#include "pgetJob.h"
#include "rmJob.h"
#include "modconfig.h"
#include "private-home.h"
// In a modular build these classes are in modules, which a test cannot link.
#ifndef MODULE_CMD_MIRROR
#include "MirrorJob.h"
#endif
#ifndef MODULE_CMD_SLEEP
#include "SleepJob.h"
#endif
#ifndef MODULE_CMD_TORRENT
#include "Torrent.h"
#endif

// A job that does nothing by itself.
class TreeJob : public Job
{
public:
   bool finished;
   explicit TreeJob(const char *line = 0) : finished(false) { if(line) cmdline.set(line); }
   int Do() { return STALL; }
   int Done() { return finished; }
   xstring &FormatStatus(xstring &s, int v, const char *prefix) { return s.appendf("%sstatus v=%d\n", prefix, v); }
};

// Deletes a job with its children and everything that they held.
static void delete_job(Job *j)
{
   SMTask::Delete(j);
   while(SMTask::CollectGarbage() > 0) {
   }
}

static Job *add_job(Job *parent, Job *j, const char *line = 0)
{
   j->SetParent(parent);
   j->AllocJobno();
   if(line)
      j->cmdline.set(line);
   return j;
}

// The expected text was taken from the code before Job got TypeName() and
// NextJob(): the command line's `jobs` must not change.
static void test_jobs_listing_text()
{
   CmdExec *shell = new CmdExec(FileAccess::New("file"), 0);
   shell->FeedCmd("queue -q\nqueue -q echo queued\n");
   shell->Roll();
   CmdExec *queue = static_cast<CmdExec *>(Job::FindJob(shell->last_bg));
   CHECK(queue != 0 && queue != shell);
   Job *outer = add_job(shell, new TreeJob("mirror one two"));
   Job *inner = new TreeJob("get inner");
   inner->AllocJobno();
   outer->AddWaiting(inner);
   (new TreeJob())->SetParent(outer);   // no number and no title, only a status
   add_job(shell, new TreeJob("sleep 100"))->Suspend();
   TreeJob *finished = new TreeJob("finished");
   finished->finished = true;
   add_job(shell, finished);
   add_job(shell, new mvJob(FileAccess::New("file"), "a", "b"), "mv a b");
   add_job(shell, new GetJob(FileAccess::New("file"), new ArgV("get")), "get x");
   add_job(shell, new SysCmdJob("true"), "!true");
   Job *awaited = new TreeJob("awaited");
   awaited->AllocJobno();
   shell->AddWaiting(awaited);
   xstring got("");
   shell->FormatJobs(got, 1);
   expect_text(got,
      "[8] awaited \n"
      "\tstatus v=1\n"
      "[7] !true \n"
      "[6] get x \n"
      "[5] mv a b \n"
      "\tmv a=>b []\n"
      "[3] sleep 100 \n"
      "\tstatus v=1\n"
      "[1] mirror one two \n"
      "\tstatus v=1\n"
      " [2] get inner \n"
      "\tstatus v=1\n"
      "\tstatus v=1\n"
      "[0] queue (file:) \n"
      "\tQueue is stopped.\n"
      "\tCommands queued:\n"
      "\t 1. echo queued\n");
   queue->RemoveFeeder();
   delete_job(shell);
}

// Walks the list from its own PrepareToDie(), when it is still on it.
class DyingJob : public TreeJob
{
public:
   int *self_seen;
   int *others_seen;
   DyingJob(int *self, int *others) : self_seen(self), others_seen(others) {}

protected:
   void PrepareToDie()
   {
      for(Job *j = Job::NextJob(0); j; j = Job::NextJob(j))
         ++*(j == this ? self_seen : others_seen);
      TreeJob::PrepareToDie();
   }
};

static const int max_made = 64;
static Job *made[max_made];
static const char *made_type[max_made];
static int made_count;

static void note(Job *j, const char *type)
{
   CHECK(j != 0 && made_count < max_made);
   made[made_count] = j;
   made_type[made_count++] = type;
}

static void add_typed(Job *parent, Job *j, const char *type)
{
   note(add_job(parent, j), type);
}

static FileCopy *idle_copy()
{
   return FileCopy::New(new FileCopyPeerMemory(xstring::get_tmp("x")), new FileCopyPeerMemory(16), false);
}

static OutputJob *add_output(Job *parent, const char *name)
{
   OutputJob *out = new OutputJob(static_cast<FDStream *>(0), name);
   add_typed(parent, out, "output");
   return out;
}

// The types whose jobs report bytes and a rate.
static bool moves_data(const char *type)
{
   return !strcmp(type, "copy") || !strcmp(type, "pget") || !strcmp(type, "cat") || !strcmp(type, "get")
          || !strcmp(type, "mget") || !strcmp(type, "mirror");
}

// The service on one job of every class, as made by the walk test.
static void check_listing_of_every_class()
{
   JobFx f;
   xarray_p<ApiJobInfo> &list = job_list();
   CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() == made_count);
   for(int k = 0; k < list.count(); k++) {
      const int i = made_count - 1 - k;
      const ApiJobInfo &j = *list[k];
      CHECK(j.core && !strcmp(j.type, made_type[i]) && !strcmp(j.label, made_type[i]));
      CHECK((made[i]->jobno < 0) == !strcmp(j.id, ""));
      CHECK((j.bytes_done >= 0) == moves_data(made_type[i]));
      CHECK((j.rate_bps >= 0) == moves_data(made_type[i]));
      CHECK(j.state != LFTP_API_JOB_WAITING && j.state != LFTP_API_JOB_CANCELLED);
      if(!strcmp(j.type, "cmd") || !strcmp(j.type, "queue"))
         CHECK(j.state == LFTP_API_JOB_RUNNING || j.state == LFTP_API_JOB_SUSPENDED);
   }
}

// Nothing is scheduled: the jobs are made and never run.
static void test_job_walk_and_type_names()
{
   CHECK(Job::NextJob(0) == 0);
   CmdExec *shell = new CmdExec(FileAccess::New("file"), 0);
   note(shell, "cmd");
   shell->FeedCmd("queue -q\nqueue -q echo queued\n");
   shell->Roll();
   CmdExec *queue = static_cast<CmdExec *>(Job::FindJob(shell->last_bg));
   note(queue, "queue");
   add_typed(shell, new TreeJob(), "job");
   add_typed(shell, new CopyJob(idle_copy(), "f", "copy"), "copy");
   add_typed(shell, new pgetJob(idle_copy(), "f", 2), "pget");
   OutputJob *out = add_output(shell, "cat");
   add_typed(shell, new CatJob(FileAccess::New("file"), out, new ArgV("cat")), "cat");
   add_typed(shell, new GetJob(FileAccess::New("file"), new ArgV("get")), "get");
   Ref<ArgV> mget_args(new ArgV("mget"));
   add_typed(shell, new mgetJob(FileAccess::New("file"), mget_args, false, false), "mget");
   add_typed(shell, new EditJob(FileAccess::New("file"), "f", "t"), "edit");
   out = add_output(shell, "cls");
   add_typed(shell, new clsJob(FileAccess::New("file"), new ArgV("cls"), new FileSetOutput(), out), "cls");
   out = add_output(shell, "echo");
   add_typed(shell, new echoJob("x", out), "echo");
   // writing made the output start a copy job of its own, which is listed too
   note(Job::NextJob(0), "copy");
   add_typed(shell, new FinderJob_List(FileAccess::New("file"), new ArgV("find"), 0), "find");
   add_typed(shell, new FinderJob_Du(FileAccess::New("file"), new ArgV("du"), 0), "du");
   add_typed(shell, new ChmodJob(FileAccess::New("file"), 0644, new ArgV("chmod")), "chmod");
   add_typed(shell, new rmJob(FileAccess::New("file"), new ArgV("rm")), "rm");
   add_typed(shell, new mkdirJob(FileAccess::New("file"), new ArgV("mkdir")), "mkdir");
   add_typed(shell, new mvJob(FileAccess::New("file"), "a", "b"), "mv");
   Ref<ArgV> mmv_args(new ArgV("mmv"));
   add_typed(shell, new mmvJob(FileAccess::New("file"), mmv_args, "d"), "mmv");
   add_typed(shell, new SysCmdJob("true"), "shell");
#ifndef MODULE_CMD_MIRROR
   add_typed(shell, new MirrorJob(0, FileAccess::New("file"), FileAccess::New("file"), "a", "b"), "mirror");
#endif
#ifndef MODULE_CMD_SLEEP
   add_typed(shell, new SleepJob(TimeInterval(3600, 0), FileAccess::New("file")), "sleep");
#endif
#ifndef MODULE_CMD_TORRENT
   add_typed(shell, new TorrentJob(0), "torrent");
#endif

   // every job once, in the order of the list, where a new job comes first
   int i = made_count;
   for(Job *j = Job::NextJob(0); j; j = Job::NextJob(j)) {
      CHECK(i > 0);
      --i;
      CHECK(j == made[i]);
      if(strcmp(j->TypeName(), made_type[i]) != 0) {
         (void)fprintf(stderr, "type [%s], wanted [%s]\n", j->TypeName(), made_type[i]);
         exit(1);
      }
   }
   CHECK(i == 0);
   check_listing_of_every_class();

   // A job that is being deleted is left out, also while it is still listed.
   int self = 0, others = 0;
   DyingJob *dying = new DyingJob(&self, &others);
   add_job(shell, dying);
   // newer, so it comes before the dying one, which is then left out mid-walk
   Job *later = add_job(shell, new TreeJob());
   dying->IncRefCount();   // kept in memory, to ask about it
   SMTask::Delete(dying);
   CHECK(self == 0 && others == made_count + 1);
   CHECK(Job::NextJob(dying) == 0);   // off the list: there is no next one
   CHECK(Job::NextJob(0) == later);
   CHECK(Job::NextJob(later) == made[made_count - 1]);
   dying->DecRefCount();
   SMTask::CollectGarbage();

   // the stand-in for a killed job that another one waits for
   Job *waiter = add_job(shell, new TreeJob());
   Job *victim = new TreeJob();
   victim->AllocJobno();
   waiter->AddWaiting(victim);
   Job::Kill(victim);
   Job *stand_in = Job::NextJob(0);
   CHECK(stand_in != 0 && stand_in != victim);
   CHECK(!strcmp(stand_in->TypeName(), "job") && stand_in->ExitCode() == 255);
   CHECK(Job::NextJob(stand_in) == waiter);
   {
      JobFx f;
      xarray_p<ApiJobInfo> &list = job_list();
      CHECK(f.jobs.ListJobs(0, 1, list).ok() && list.count() == 1);
      CHECK(!strcmp(list[0]->type, "job") && !strcmp(list[0]->id, ""));
      CHECK(list[0]->state == LFTP_API_JOB_FAILED && !strcmp(list[0]->error_message, "exit code 255"));
   }

   queue->RemoveFeeder();
   delete_job(shell);
   CHECK(Job::NextJob(0) == 0);
}

// A core job of any type, with numbers, that counts what is asked of it.
class CountedJob : public TreeJob
{
public:
   const char *type;
   int code;
   long long bytes;
   double speed;
   int done_calls, code_calls, bytes_calls, rate_calls;

   explicit CountedJob(const char *t, const char *line = 0)
      : TreeJob(line), type(t), code(0), bytes(0), speed(0)
   {
      Forget();
   }
   void Forget() { done_calls = code_calls = bytes_calls = rate_calls = 0; }
   bool Untouched() const { return !done_calls && !code_calls && !bytes_calls && !rate_calls; }
   const char *TypeName() const { return type; }
   int Done() { done_calls++; return finished; }
   int ExitCode() { code_calls++; return code; }
   off_t GetBytesCount() { bytes_calls++; return bytes; }
   double GetTransferRate() { rate_calls++; return speed; }
};

static void core_id_of(const Job *j, xstring &id)
{
   id.set("");
   if(j->jobno >= 0)
      id.setf("core-%d", j->jobno);
}

static const char secret[] = "S3cretPw";
static const char secret_line[] = "get ftp://bob:S3cretPw@host/S3cretPw.txt";

// What every core job's record says, whatever the job is.
static void check_core_record(const ApiJobInfo &j)
{
   CHECK(j.core && j.kind == 0);
   CHECK(!strcmp(j.label, j.type));
   CHECK(!strcmp(j.session_id, "") && !strcmp(j.queue_id, ""));
   CHECK(!strcmp(j.schedule_id, "") && !strcmp(j.op_id, ""));
   CHECK(j.created_ms == -1 && j.start_ms == -1 && j.end_ms == -1);
   CHECK(j.items_ok == -1 && j.items_failed == -1 && j.bytes_total == -1 && j.eta_sec == -1);
   const char *const texts[] = { j.id, j.parent_id, j.type, j.label, j.error_message };
   for(int i = 0; i < 5; i++)
      CHECK(texts[i] != 0 && !holds(texts[i], secret));
   if(j.state != LFTP_API_JOB_FAILED)
      CHECK(j.error_code == LFTP_API_OK && !strcmp(j.error_message, ""));
}

// The record of `job` in `list`, which must hold it at `at`.
static const ApiJobInfo &listed_at(const xarray_p<ApiJobInfo> &list, int at, const Job *job,
                                   const Job *parent, lftp_api_job_state_t state)
{
   CHECK(at < list.count());
   const ApiJobInfo &j = *list[at];
   xstring id, parent_id("");
   core_id_of(job, id);
   if(parent)
      core_id_of(parent, parent_id);
   CHECK(!strcmp(j.id, id) && !strcmp(j.parent_id, parent_id));
   CHECK(!strcmp(j.type, job->TypeName()));
   CHECK(j.state == state);
   check_core_record(j);
   return j;
}

static void expect_denied(JobFx &f, const char *id, lftp_api_err_t code)
{
   expect_error(f.jobs.KillJob(id), code, "job_id");
   expect_error(f.jobs.SuspendJob(id), code, "job_id");
   expect_error(f.jobs.ResumeJob(id), code, "job_id");
   expect_error(f.jobs.ReleaseJob(id), code, "job_id");
}

static void expect_no_job(JobFx &f, const char *id)
{
   ApiJobInfo info;
   expect_error(f.jobs.GetJob(id, &info), LFTP_API_ERR_NOT_FOUND, "job_id");
   expect_error(f.jobs.GetJobErrors(id, job_errors()), LFTP_API_ERR_NOT_FOUND, "job_id");
   expect_denied(f, id, LFTP_API_ERR_NOT_FOUND);
}

static void test_core_jobs_are_listed_read_only()
{
   JobFx f;
   CmdExec *shell = new CmdExec(FileAccess::New("file"), 0);
   shell->AllocJobno();
   CmdExec::top = shell;

   CountedJob *running = new CountedJob("get", secret_line);
   running->bytes = 10;
   running->speed = 20.9;
   add_job(shell, running);
   CountedJob *child = new CountedJob("copy", secret_line);
   add_job(running, child);
   Job *unnumbered = new TreeJob(secret_line);
   unnumbered->SetParent(running);
   Job *grandchild = add_job(unnumbered, new TreeJob(secret_line));
   CountedJob *suspended = new CountedJob("mirror", secret_line);
   add_job(shell, suspended);
   suspended->Suspend();
   CountedJob *done = new CountedJob("mkdir", secret_line);
   done->finished = true;
   done->bytes = 7;
   done->speed = 7;
   add_job(shell, done);
   CountedJob *failed = new CountedJob("rm", secret_line);
   failed->finished = true;
   failed->code = 3;
   add_job(shell, failed);
   // With no feeder and nothing to do, its Done() would say true: it is not asked.
   Job *cmd = add_job(shell, new CmdExec(FileAccess::New("file"), 0), secret_line);
   Job *stopped = add_job(shell, new CmdExec(FileAccess::New("file"), 0), secret_line);
   stopped->Suspend();

   // every job but the shell, the newest first
   xarray_p<ApiJobInfo> &list = job_list();
   CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() == 9);
   listed_at(list, 0, stopped, 0, LFTP_API_JOB_SUSPENDED);
   listed_at(list, 1, cmd, 0, LFTP_API_JOB_RUNNING);
   const ApiJobInfo &bad = listed_at(list, 2, failed, 0, LFTP_API_JOB_FAILED);
   CHECK(bad.error_code == LFTP_API_ERR_INTERNAL && !strcmp(bad.error_message, "exit code 3"));
   const ApiJobInfo &good = listed_at(list, 3, done, 0, LFTP_API_JOB_DONE);
   check_numbers_unknown(good);
   listed_at(list, 4, suspended, 0, LFTP_API_JOB_SUSPENDED);
   listed_at(list, 5, grandchild, 0, LFTP_API_JOB_RUNNING);   // its parent has no id
   const ApiJobInfo &quiet = listed_at(list, 6, unnumbered, running, LFTP_API_JOB_RUNNING);
   CHECK(!strcmp(quiet.id, ""));
   listed_at(list, 7, child, running, LFTP_API_JOB_RUNNING);
   const ApiJobInfo &moving = listed_at(list, 8, running, 0, LFTP_API_JOB_RUNNING);
   CHECK(moving.bytes_done == 10 && moving.rate_bps == 20);

   // each function at most once, and none for numbers that a type does not have
   CHECK(running->done_calls == 1 && running->code_calls == 0);
   CHECK(running->bytes_calls == 1 && running->rate_calls == 1);
   CHECK(failed->done_calls == 1 && failed->code_calls == 1);
   CHECK(done->done_calls == 1 && done->code_calls == 1);
   CHECK(done->bytes_calls == 0 && done->rate_calls == 0);

   // one job by its id
   xstring running_id, done_id, suspended_id, shell_id;
   core_id_of(running, running_id);
   core_id_of(done, done_id);
   core_id_of(suspended, suspended_id);
   core_id_of(shell, shell_id);
   ApiJobInfo info;
   CHECK(f.jobs.GetJob(running_id, &info).ok());
   CHECK(!strcmp(info.id, running_id) && !strcmp(info.type, "get") && info.bytes_done == 10);
   check_core_record(info);
   // the id may be the one in the record that is filled
   CHECK(f.jobs.GetJob(info.id, &info).ok() && !strcmp(info.id, running_id));
   const ApiJobInfo copy(info);
   CHECK(copy.core);
   CHECK(f.jobs.GetJobErrors(running_id, job_errors()).ok());

   // nothing changes a core job
   const char *const there[] = { running_id, done_id, suspended_id };
   for(int i = 0; i < 3; i++)
      expect_denied(f, there[i], LFTP_API_ERR_POLICY_DENIED);
   f.jobs.Tick();
   CHECK(!running->IsSuspended() && suspended->IsSuspended());
   CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() == 9);
   expect_events(f, "");

   // the shell is no job; only the exact id names one
   xstring padded, wrapped;
   padded.setf("core-0%d", running->jobno);
   wrapped.setf("core-%llu", 4294967296ULL + running->jobno);
   const char *const missing[] = { shell_id, "core-999", "core-", "core--1", padded, wrapped,
                                   "core-99999999999999999999" };
   for(int i = 0; i < 7; i++)
      expect_no_job(f, missing[i]);
   expect_error(f.jobs.KillJob(""), LFTP_API_ERR_INVALID_ARGUMENT, "job_id");
   expect_error(f.jobs.GetJob("", &info), LFTP_API_ERR_INVALID_ARGUMENT, "job_id");

   // the API's own jobs come first, and a page asks no job outside it
   xstring own;
   f.Sleep(100000, own);
   (void)f.Events();
   CHECK(!f.Job(own).core);
   running->Forget();
   failed->Forget();
   CHECK(f.jobs.ListJobs(0, 1, list).ok() && list.count() == 1);
   CHECK(!list[0]->core && !strcmp(list[0]->id, own));
   CHECK(running->Untouched() && failed->Untouched());
   CHECK(f.jobs.ListJobs(2, 2, list).ok() && list.count() == 2);
   listed_at(list, 0, cmd, 0, LFTP_API_JOB_RUNNING);
   listed_at(list, 1, failed, 0, LFTP_API_JOB_FAILED);
   CHECK(running->Untouched() && failed->done_calls == 1);
   CHECK(f.jobs.ListJobs(10, 0, list).ok() && list.count() == 0);
   CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() == 10);
   CHECK(!list[0]->core && list[1]->core);
   CHECK(f.jobs.ReleaseJob(own).code == LFTP_API_ERR_CONFLICT);
   CHECK(f.jobs.KillJob(own).ok() && f.jobs.ReleaseJob(own).ok());
   (void)f.Events();

   // a job can go between two calls
   delete_job(done);
   CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() == 8);
   listed_at(list, 3, suspended, 0, LFTP_API_JOB_SUSPENDED);
   expect_no_job(f, done_id);

   // Before it is collected: its numbered child is now the shell's, the other
   // one and that one's child are gone with it.
   running->DeleteLater();
   CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() == 5);
   listed_at(list, 3, suspended, 0, LFTP_API_JOB_SUSPENDED);
   listed_at(list, 4, child, 0, LFTP_API_JOB_RUNNING);
   expect_no_job(f, running_id);
   expect_events(f, "");

   CmdExec::top = 0;
   while(SMTask::CollectGarbage() > 0) {
   }
   CHECK(Job::NextJob(0) == 0);
}

// The list is the core's own: `jobs` sorts it, and the API shows it as it is.
static void test_a_formatted_job_list_is_sorted()
{
   JobFx f;
   CmdExec *shell = new CmdExec(FileAccess::New("file"), 0);
   shell->AllocJobno();
   CmdExec::top = shell;
   Job *first = add_job(shell, new TreeJob("first"));
   Job *second = add_job(shell, new TreeJob("second"));
   Job *third = add_job(shell, new TreeJob("third"));
   Job *const newest_first[] = { third, second, first };
   Job *const sorted[] = { first, second, third };
   for(int pass = 0; pass < 2; pass++) {
      xarray_p<ApiJobInfo> &list = job_list();
      CHECK(f.jobs.ListJobs(0, 0, list).ok() && list.count() == 3);
      for(int i = 0; i < 3; i++)
         listed_at(list, i, pass ? sorted[i] : newest_first[i], 0, LFTP_API_JOB_RUNNING);
      xstring text("");
      shell->FormatJobs(text, 0);
   }
   CmdExec::top = 0;
   delete_job(shell);
   CHECK(Job::NextJob(0) == 0);
}

// The first one in main(): it needs an empty job list and literal job numbers.
static void test_core_jobs()
{
   test_jobs_listing_text();
   test_job_walk_and_type_names();
   test_core_jobs_are_listed_read_only();
   test_a_formatted_job_list_is_sorted();
}

// ---------------------------------------------------------------------------
// ApiObservers: setting events, the level of a connection, session events
// ---------------------------------------------------------------------------

static const char *const no_value = 0;       // ResMgr::Set() with it unsets

// "type:subject" for each event after `cursor`, which moves on.
static void expect_observed(const ApiEventBus &bus, unsigned long long &cursor, const char *expected)
{
   ReadResult r(bus, cursor);
   CHECK(r.code == LFTP_API_OK);
   cursor = r.next;
   xstring got;
   got.set("");
   for(int i = 0; i < r.ev.count(); i++) {
      const ApiEvent &e = *r.ev[i];
      const char *type = e.type == API_EVENT_SETTING_CHANGED ? "set"
                         : e.type == API_EVENT_SESSION_CONNECTED ? "up"
                         : e.type == API_EVENT_SESSION_DISCONNECTED ? "down" : "?";
      got.appendf("%s:%s;", type, S(e.subject_id));
      CHECK(!*S(e.text) && e.bytes_done == -1 && e.items_done == -1);
   }
   if(strcmp(got.get(), expected) != 0) {
      (void)fprintf(stderr, "events \"%s\", expected \"%s\"\n", got.get(), expected);
      CHECK(!"unexpected events");
   }
}

static void test_setting_observer()
{
   ApiEventBus bus, other;
   unsigned long long cursor = 0, other_cursor = 0;
   ApiSettingObserver watch(bus);

   CHECK(ResMgr::Set("net:limit-rate", 0, "1000") == 0);       // off: nothing
   CHECK(bus.LastSeq() == 0);
   CHECK(bus.Enable(API_EVENT_ALL & ~API_EVENT_SETTING_CHANGED).ok());
   CHECK(ResMgr::Set("net:limit-rate", 0, "2000") == 0);
   CHECK(bus.LastSeq() == 0);
   CHECK(bus.Enable(API_EVENT_ALL).ok());

   CHECK(ResMgr::Set("net:limit-rate", 0, "3000") == 0);
   expect_observed(bus, cursor, "set:net:limit-rate;");
   CHECK(ResMgr::Set("net:limit-rate", "example.org", "4000") == 0);
   expect_observed(bus, cursor, "set:net:limit-rate;");
   CHECK(ResMgr::Set("net:limit-r", 0, no_value) == 0);               // an abbreviation, and an unset
   expect_observed(bus, cursor, "set:net:limit-rate;");
   CHECK(ResMgr::Set("net:limit-rate", 0, no_value) == 0);            // nothing to unset: no change
   CHECK(ResMgr::Set("net:limit-rate", 0, "not a number") != 0);
   expect_observed(bus, cursor, "");

   // a secret: the name only, never the value or the closure
   CHECK(ResMgr::Set("http:cookie", "sentinel-host", "sid=sentinel-value") == 0);
   ReadResult r(bus, cursor);
   CHECK(r.ev.count() == 1 && r.ev[0]->type == API_EVENT_SETTING_CHANGED);
   CHECK(r.ev[0]->subject_id.eq("http:cookie") && !*S(r.ev[0]->text));
   expect_observed(bus, cursor, "set:http:cookie;");
   CHECK(ResMgr::Set("http:cookie", "sentinel-host", no_value) == 0);
   expect_observed(bus, cursor, "set:http:cookie;");

   // "anything may have changed", and a name that is no setting
   static const char *const unknown[] = { 0, "", "sentinel:not-a-setting",
                                          "net:limit-r" };     // only full names are known
   for(int i = 0; i < 4; i++) {
      ResClient::ReconfigAll(unknown[i]);
      expect_observed(bus, cursor, "set:;");
   }

   // one observer per context: each gets its own events
   {
      CHECK(other.Enable(API_EVENT_SETTING_CHANGED).ok());
      ApiSettingObserver second(other);
      CHECK(ResMgr::Set("net:limit-rate", 0, "5000") == 0);
      expect_observed(bus, cursor, "set:net:limit-rate;");
      expect_observed(other, other_cursor, "set:net:limit-rate;");
   }
   CHECK(ResMgr::Set("net:limit-rate", 0, no_value) == 0);
   expect_observed(bus, cursor, "set:net:limit-rate;");
   expect_observed(other, other_cursor, "");
}

struct Seen {
   const char *id;
   ApiConnLevel level;
};

static void look(ApiSessionObserver &o, const Seen *seen, int n)
{
   CHECK(o.Begin());
   for(int i = 0; i < n; i++)
      o.See(seen[i].id, seen[i].level);
   o.End();
}

static void test_session_observer()
{
   ApiEventBus bus;
   unsigned long long cursor = 0;
   ApiSessionObserver o(bus);
   const Seen up1[] = { { "s1", API_CONN_LOGGED_IN }, { "s2", API_CONN_NONE } };
   const Seen none1[] = { { "s1", API_CONN_NONE }, { "s2", API_CONN_NONE } };
   const Seen unsure[] = { { "s1", API_CONN_UNSURE }, { "s2", API_CONN_UNSURE } };

   // off: nothing is compared
   CHECK(!o.Begin());
   o.See("s1", API_CONN_LOGGED_IN);
   o.End();
   CHECK(o.Looks() == 0 && o.Tracked() == 0 && bus.LastSeq() == 0);
   CHECK(bus.Enable(API_EVENT_ALL & ~(API_EVENT_SESSION_CONNECTED | API_EVENT_SESSION_DISCONNECTED)).ok());
   CHECK(!o.Begin());
   o.End();
   CHECK(o.Looks() == 0);

   // switched on: the connected sessions are reported once
   CHECK(bus.Enable(API_EVENT_ALL).ok());
   look(o, up1, 2);
   expect_observed(bus, cursor, "up:s1;");
   look(o, up1, 2);
   expect_observed(bus, cursor, "");
   CHECK(o.Looks() == 2);

   // inside one step the connection may move between objects, in any order
   const Seen over[] = { { "s1", API_CONN_NONE }, { "s1", API_CONN_LOGGED_IN }, { "s1", API_CONN_UNSURE } };
   look(o, over, 3);
   const Seen over2[] = { { "s1", API_CONN_LOGGED_IN }, { "s1", API_CONN_NONE } };
   look(o, over2, 2);
   expect_observed(bus, cursor, "");

   // unsure keeps what was: it neither connects nor disconnects
   look(o, unsure, 2);
   expect_observed(bus, cursor, "");
   look(o, none1, 2);
   expect_observed(bus, cursor, "down:s1;");
   look(o, unsure, 2);
   look(o, none1, 2);
   expect_observed(bus, cursor, "");

   // a session that is gone, and one that appears connected
   look(o, up1, 2);
   expect_observed(bus, cursor, "up:s1;");
   const Seen adopted[] = { { "s3", API_CONN_LOGGED_IN } };
   look(o, adopted, 1);
   expect_observed(bus, cursor, "down:s1;up:s3;");
   CHECK(o.Tracked() == 1);
   look(o, 0, 0);
   expect_observed(bus, cursor, "down:s3;");
   CHECK(o.Tracked() == 0);

   // switched off and on again: the level is told again
   look(o, up1, 2);
   expect_observed(bus, cursor, "up:s1;");
   CHECK(bus.Enable(API_EVENT_JOB_CREATED).ok());
   CHECK(!o.Begin() && o.Tracked() == 0);
   CHECK(bus.Enable(API_EVENT_ALL).ok());
   look(o, up1, 2);
   expect_observed(bus, cursor, "up:s1;");
   // the same when no step saw it off: the caller says so
   bus.Disable();
   CHECK(bus.Enable(API_EVENT_ALL).ok());
   o.Restart();
   cursor = bus.LastSeq();
   look(o, up1, 2);
   expect_observed(bus, cursor, "up:s1;");

   // the mask begins to include "connected"
   o.Restart();
   CHECK(bus.Enable(API_EVENT_SESSION_DISCONNECTED).ok());
   look(o, up1, 2);
   expect_observed(bus, cursor, "");
   CHECK(bus.Enable(API_EVENT_SESSION_DISCONNECTED | API_EVENT_SESSION_CONNECTED).ok());
   look(o, up1, 2);
   expect_observed(bus, cursor, "up:s1;");
   CHECK(bus.Enable(API_EVENT_SESSION_CONNECTED).ok());
   look(o, none1, 2);
   look(o, up1, 2);
   expect_observed(bus, cursor, "up:s1;");                     // the "down" was not wanted
   CHECK(bus.Enable(API_EVENT_SESSION_DISCONNECTED).ok());
   look(o, up1, 2);
   look(o, none1, 2);
   expect_observed(bus, cursor, "down:s1;");
}

// One FileAccess against the mocks; the level is looked at after every step.
struct ConnFx {
   MockFtpServer *ftp;
   MockHttpServer *http;
   SMTaskRef<FileAccess> fa;
   bool was_in;                // LOGGED_IN has been seen since the last Forget()
   bool was_none;              // NONE has

   ConnFx(const char *proto, const char *host, int port, const char *user, const char *pass,
          MockFtpServer *f = 0, MockHttpServer *h = 0)
      : ftp(f), http(h), was_in(false), was_none(false)
   {
      fa = FileAccess::New(proto);
      CHECK(fa != 0);
      char number[16];
      (void)snprintf(number, sizeof(number), "%d", port);
      fa->Connect(host, port > 0 ? number : 0);
      fa->Login(user, pass);
   }
   ApiConnLevel Level() const { return api_connection_level(fa.get()); }
   void Forget() { was_in = was_none = false; }
   void Step()
   {
      if(ftp)
         ftp->Step();
      if(http)
         http->Step();
      SMTask::Schedule();
      const ApiConnLevel level = Level();
      was_in |= level == API_CONN_LOGGED_IN;
      was_none |= level == API_CONN_NONE;
      SMTask::CollectGarbage();
      usleep(300);
   }
   void Pump(int n)
   {
      for(int i = 0; i < n; i++)
         Step();
   }
   void Until(ApiConnLevel want, int line = __builtin_LINE())
   {
      for(int i = 0; i < 20000; i++) {
         if(Level() == want)
            return;
         Step();
      }
      (void)fprintf(stderr, "line %d: level %d, wanted %d, status \"%s\"\n", line, static_cast<int>(Level()),
                    static_cast<int>(want), fa->CurrentStatus());
      CHECK(!"the level was not reached");
   }
   // Changes the directory and returns the result; the connection is kept.
   int Run(const char *path)
   {
      fa->Chdir(path);
      fa->DontSleep();          // no delay before a reconnection
      int res = FA::IN_PROGRESS;
      for(int i = 0; i < 20000 && res == FA::IN_PROGRESS; i++) {
         Step();
         res = fa->Done();
      }
      CHECK(res != FA::IN_PROGRESS);
      fa->Close();
      return res;
   }
};

static void write_text(const char *path, const char *text)
{
   FILE *f = fopen(path, "w");
   CHECK(f != 0 && fputs(text, f) >= 0 && fclose(f) == 0);
}

// A port of the loopback that nothing listens on.
static int closed_port()
{
   int port = 0;
   int fd = mock_listen(&port);
   CHECK(fd >= 0 && close(fd) == 0);
   return port;
}

// Logged in and idle, then closed by net:idle, which is read at the login.
static void check_idle_disconnect(const char *proto, const char *host, int port, const char *path,
                                  MockHttpServer *http = 0, ApiConnLevel idle = API_CONN_LOGGED_IN)
{
   CHECK(ResMgr::Set("net:idle", 0, "0") == 0);
   {
      ConnFx c(proto, host, port, "test", "pw", 0, http);
      CHECK(c.Run(path) == FA::OK);
      CHECK(c.Level() == idle);
      c.Until(API_CONN_NONE);
   }
   CHECK(ResMgr::Set("net:idle", 0, no_value) == 0);
}

static void test_ftp_level(const char *sync_mode)
{
   CHECK(ResMgr::Set("ftp:sync-mode", 0, sync_mode) == 0);
   {
      MockFtpServer srv;
      srv.tree.AddFile("/home/alice/f", "data", 0644);
      srv.hold_verb.set("PASS");
      srv.hold_in_order = true;                        // as a server, with pipelined commands
      ConnFx c("ftp", "127.0.0.1", srv.Port(), "alice", "goodpass", &srv);
      CHECK(c.Level() == API_CONN_NONE);
      c.fa->Chdir("/home");
      for(int i = 0; i < 20000 && !srv.Saw("PASS "); i++)
         c.Step();
      c.Pump(50);
      CHECK(srv.Saw("PASS ") && c.fa->IsConnected() && !c.was_in);   // the password is not yet accepted
      srv.Release();
      for(int i = 0; i < 20000 && c.fa->Done() == FA::IN_PROGRESS; i++)
         c.Step();
      CHECK(c.fa->Done() == FA::OK);
      c.fa->Close();
      c.Until(API_CONN_LOGGED_IN);

      // a transfer on the same connection never looks like a disconnect
      c.Forget();
      srv.stall_data = true;
      c.fa->Open("/home/alice/f", FA::RETRIEVE);
      for(int i = 0; i < 20000 && !srv.Saw("RETR "); i++)
         c.Step();
      c.Until(API_CONN_LOGGED_IN);
      c.Pump(50);
      CHECK(c.Level() == API_CONN_LOGGED_IN && !c.was_none);
      c.fa->Close();
      srv.stall_data = false;

      // the server drops the connection
      srv.DropAll();
      c.Until(API_CONN_NONE);

   }
   {
      // an idle disconnect (the setting is read when the object logs in)
      MockFtpServer srv;
      CHECK(ResMgr::Set("net:idle", 0, "0") == 0);
      // with QUIT, an idle time of 0 never gets as far as sending it
      CHECK(ResMgr::Set("ftp:use-quit", 0, "no") == 0);
      ConnFx c("ftp", "127.0.0.1", srv.Port(), "alice", "goodpass", &srv);
      CHECK(c.Run("/home") == FA::OK);
      CHECK(c.Level() == API_CONN_LOGGED_IN);
      c.Until(API_CONN_NONE);
      c.Pump(50);
      CHECK(ResMgr::Set("net:idle", 0, no_value) == 0);
      CHECK(ResMgr::Set("ftp:use-quit", 0, no_value) == 0);
      CHECK(srv.OpenClients() == 0 && c.Level() == API_CONN_NONE);
   }
   {
      // a wrong password never counts, not even on the connection that stays open
      MockFtpServer srv;
      ConnFx c("ftp", "127.0.0.1", srv.Port(), "alice", "wrongpass", &srv);
      CHECK(c.Run("/home") == FA::LOGIN_FAILED);
      c.Pump(300);
      CHECK(!c.was_in && c.Level() != API_CONN_LOGGED_IN);
      c.fa->Open("", FA::CONNECT_VERIFY);
      c.Pump(100);
      c.fa->Close();
      c.Pump(100);
      CHECK(!c.was_in);
   }
   {
      // the password stops working, with the home already known
      MockFtpServer srv;
      ConnFx c("ftp", "127.0.0.1", srv.Port(), "alice", "goodpass", &srv);
      CHECK(c.Run("/home") == FA::OK);
      srv.DropAll();
      c.Until(API_CONN_NONE);
      srv.reject_pass = true;
      c.Forget();
      CHECK(c.Run("/srv") == FA::LOGIN_FAILED);
      c.Pump(100);
      CHECK(!c.was_in && c.Level() != API_CONN_LOGGED_IN);

      // a command right behind PASS, with no directory change between them
      ConnFx d("ftp", "127.0.0.1", srv.Port(), "alice", "goodpass", &srv);
      d.fa->Open("/srv/x", FA::REMOVE);
      d.fa->DontSleep();
      for(int i = 0; i < 2000 && d.fa->Done() == FA::IN_PROGRESS; i++)
         d.Step();
      CHECK(d.fa->Done() == FA::LOGIN_FAILED && d.Level() == API_CONN_NONE);
      d.fa->Close();
      d.Pump(100);
      CHECK(!d.was_in && d.Level() != API_CONN_LOGGED_IN);
   }
   {
      // connections in the making
      MockFtpServer srv;
      srv.stall_verb.set("USER");
      ConnFx c("ftp", "127.0.0.1", srv.Port(), "alice", "goodpass", &srv);
      c.fa->Chdir("/home");
      for(int i = 0; i < 20000 && !srv.Saw("USER "); i++)
         c.Step();
      c.Pump(50);
      CHECK(c.fa->IsConnected() && c.Level() == API_CONN_NONE && !c.was_in);

      int port = 0;
      int silent = mock_listen(&port);                        // accepts, and never greets
      ConnFx g("ftp", "127.0.0.1", port, "alice", "goodpass");
      g.fa->Chdir("/home");
      g.Pump(200);
      CHECK(g.fa->IsConnected() && g.Level() == API_CONN_NONE && !g.was_in);
      g.fa->Close();
      CHECK(close(silent) == 0);

      ConnFx r("ftp", "127.0.0.1", closed_port(), "alice", "goodpass");
      r.fa->Chdir("/home");
      r.Pump(100);
      CHECK(!r.was_in && r.Level() == API_CONN_NONE);
      r.fa->Close();
   }
   CHECK(ResMgr::Set("ftp:sync-mode", 0, no_value) == 0);
}

static void test_http_level()
{
   static const char *const protos[] = { "http", "hftp" };
   for(int p = 0; p < 2; p++) {
      MockHttpServer srv;
      srv.tree.AddDir("/d");
      // hftp is FTP through an HTTP proxy
      ConnFx c(protos[p], "127.0.0.1", srv.Port(), 0, 0, 0, &srv);
      if(p == 1) {
         xstring proxy;
         proxy.setf("http://127.0.0.1:%d", srv.Port());
         CHECK(ResMgr::Set("hftp:proxy", 0, proxy) == 0);
      }
      CHECK(c.Level() == API_CONN_NONE);
      c.fa->Chdir("/d");
      c.Until(API_CONN_LOGGED_IN);                            // a socket that is open
      c.fa->Close();
      c.Pump(50);
      srv.DropAll();
      c.Until(API_CONN_NONE);
      c.fa->Chdir("/d");
      c.fa->DontSleep();
      c.Until(API_CONN_LOGGED_IN);
      c.fa->Close();
      // with a user name an idle hftp connection does not tell (see test_proxy_levels())
      check_idle_disconnect(protos[p], "127.0.0.1", srv.Port(), "/d", &srv,
                            p == 1 ? API_CONN_UNSURE : API_CONN_LOGGED_IN);
      if(p == 1)
         CHECK(ResMgr::Set("hftp:proxy", 0, no_value) == 0);
   }
   ConnFx r("http", "127.0.0.1", closed_port(), 0, 0);
   r.fa->Chdir("/d");
   r.Pump(100);
   CHECK(!r.was_in && r.Level() == API_CONN_NONE);
   r.fa->Close();
}

// Through a proxy. hftp with a user name: the proxy has to answer before the
// session counts, as it is the one that logs in. https: a CONNECT in progress is
// no connection.
static void test_proxy_levels()
{
   int port = 0;
   const int silent = mock_listen(&port);       // accepts, and never answers
   xstring proxy;
   proxy.setf("http://127.0.0.1:%d", port);
   CHECK(ResMgr::Set("hftp:proxy", 0, proxy) == 0);
   {
      ConnFx c("hftp", "127.0.0.1", 21, "alice", "goodpass");
      c.fa->Chdir("/d");
      for(int i = 0; i < 20000 && c.fa->IsConnected() < 2; i++)
         c.Step();
      c.Pump(50);
      CHECK(c.fa->IsConnected() == 2);
      CHECK(c.Level() == API_CONN_UNSURE && !c.was_in);
      c.fa->Close();
   }
   CHECK(close(silent) == 0);
   {
      // and when it answers
      MockHttpServer srv;
      srv.tree.AddDir("/d");
      srv.tree.AddFile("/d/f", "data", 0644);
      proxy.setf("http://127.0.0.1:%d", srv.Port());
      CHECK(ResMgr::Set("hftp:proxy", 0, proxy) == 0);
      CHECK(ResMgr::Set("hftp:use-type", 0, "no") == 0);    // the mock has no ";type="
      ConnFx c("hftp", "127.0.0.1", 21, "alice", "goodpass", 0, &srv);
      c.fa->Open("d/f", FA::RETRIEVE);
      c.Until(API_CONN_LOGGED_IN);             // the body is on its way
      CHECK(srv.Saw("GET ftp://") && srv.Saw("/d/f HTTP/"));
      c.fa->Close();
      c.Pump(50);
      CHECK(c.fa->IsConnected() == 2 && c.Level() == API_CONN_UNSURE);
      // a refusal never counts
      srv.Fail("/d/f", 403);
      c.Forget();
      c.fa->Open("d/f", FA::RETRIEVE);
      c.fa->DontSleep();
      c.Pump(200);
      CHECK(c.fa->Done() != FA::OK && !c.was_in);
      c.fa->Close();
   }
   CHECK(ResMgr::Set("hftp:proxy", 0, no_value) == 0);
   CHECK(ResMgr::Set("hftp:use-type", 0, no_value) == 0);
#if USE_SSL
   {
      const int mute = mock_listen(&port);
      proxy.setf("http://127.0.0.1:%d", port);
      CHECK(ResMgr::Set("https:proxy", 0, proxy) == 0);
      ConnFx c("https", "127.0.0.1", 443, 0, 0);
      c.fa->Chdir("/d");
      int peer = -1;
      xstring request;
      request.set("");
      for(int i = 0; i < 20000 && !strstr(request, "\r\n\r\n"); i++) {
         c.Step();
         if(peer < 0) {
            peer = accept(mute, 0, 0);
            if(peer >= 0)
               CHECK(fcntl(peer, F_SETFL, O_NONBLOCK) == 0);
         }
         if(peer >= 0)
            CHECK(mock_recv_all(peer, request));
      }
      CHECK(!strncmp(request, "CONNECT 127.0.0.1:443 ", 22));
      c.Pump(50);
      CHECK(c.fa->IsConnected() == 1 && c.Level() == API_CONN_NONE && !c.was_in);
      c.fa->Close();
      CHECK(close(peer) == 0 && close(mute) == 0);
      CHECK(ResMgr::Set("https:proxy", 0, no_value) == 0);
   }
#endif
}

// SFTP and FISH run a program in place of ssh.
static void test_ssh_level()
{
   char self[4096];
   const ssize_t len = readlink("/proc/self/exe", self, sizeof(self) - 1);
   CHECK(len > 0);
   self[len] = 0;
   char dir[] = "/tmp/lftp-api-conn-XXXXXX";
   CHECK(mkdtemp(dir) != 0);
   xstring silent, shell, refusing, mortal, pid_file, body;
   join_path(silent, dir, "silent.sh");
   join_path(shell, dir, "shell.sh");
   // (fd 3 keeps the output of the two silent ones open, as ssh does: a shell may
   // replace itself with "cat", and lftp would read the end of the connection)
   write_text(silent, "#!/bin/sh\nexec cat 3>&1 >/dev/null\n");
   body.setf("#!/bin/sh\necho FISH:\ncd '%s' || exit 1\nexec /bin/sh\n", dir);
   write_text(shell, body);
   // asks twice, as ssh does after a wrong password
   join_path(refusing, dir, "refusing.sh");
   write_text(refusing, "#!/bin/sh\nprintf 'Password: ' >&2\nread x </dev/tty\nprintf 'Password: ' >&2\n"
                        "exec cat 3>&1 >/dev/null\n");
   // leaves its process id behind and becomes the server
   join_path(pid_file, dir, "pid");
   join_path(mortal, dir, "mortal.sh");
   body.setf("#!/bin/sh\necho $$ >'%s'\nif test \"$1\" = fish; then exec '%s'; fi\nexec '%s' --mock-sftp plain\n",
             pid_file.get(), shell.get(), self);
   write_text(mortal, body);
   CHECK(chmod(silent, 0700) == 0 && chmod(shell, 0700) == 0);
   CHECK(chmod(refusing, 0700) == 0 && chmod(mortal, 0700) == 0);

   static const char *const protos[] = { "sftp", "fish" };
   for(int p = 0; p < 2; p++) {
      xstring var, prog;
      var.setf("%s:connect-program", protos[p]);
      // a connection in the making: the program runs, the other side says nothing
      CHECK(ResMgr::Set(var, 0, silent) == 0);
      {
         ConnFx c(protos[p], "mock-silent", 0, "test", "pw");
         c.fa->Chdir(".");
         for(int i = 0; i < 20000 && c.fa->IsConnected() < 2; i++)
            c.Step();
         c.Pump(100);
         CHECK(c.fa->IsConnected() == 2 && c.Level() == API_CONN_NONE && !c.was_in);
         c.fa->Close();
         CHECK(c.Level() == API_CONN_NONE);
      }
      if(p == 0)
         prog.setf("'%s' --mock-sftp 'plain'", self);
      else
         prog.set(shell);
      CHECK(ResMgr::Set(var, 0, prog) == 0);
      {
         ConnFx c(protos[p], "mock-host", 0, "test", "pw");
         CHECK(c.Level() == API_CONN_NONE);
         c.fa->Chdir(".");
         c.Until(API_CONN_LOGGED_IN);
         c.Forget();
         for(int i = 0; i < 20000 && c.fa->Done() == FA::IN_PROGRESS; i++)
            c.Step();
         CHECK(c.fa->Done() == FA::OK);
         c.fa->Close();
         c.Pump(50);
         CHECK(c.Level() == API_CONN_LOGGED_IN && !c.was_none);
         c.fa->Disconnect();
         CHECK(c.Level() == API_CONN_NONE);
         c.fa->Chdir(".");
         c.fa->DontSleep();
         c.Until(API_CONN_LOGGED_IN);
         c.fa->Close();
      }
      check_idle_disconnect(protos[p], "mock-host", 0, ".");
      CHECK(ResMgr::Set(var, 0, refusing) == 0);
      {
         ConnFx c(protos[p], "mock-host", 0, "test", "wrong");
         CHECK(c.Run(".") == FA::LOGIN_FAILED);
         c.Pump(50);
         CHECK(!c.was_in && c.Level() == API_CONN_NONE);
      }
      prog.setf("'%s' %s", mortal.get(), protos[p]);
      CHECK(ResMgr::Set(var, 0, prog) == 0);
      {
         ConnFx c(protos[p], "mock-host", 0, "test", "pw");
         (void)c.Run(".");                                  // any answer of the server
         CHECK(c.Level() == API_CONN_LOGGED_IN);
         FILE *f = fopen(pid_file, "r");
         char line[32];
         CHECK(f != 0 && fgets(line, sizeof(line), f) != 0 && fclose(f) == 0);
         const pid_t pid = static_cast<pid_t>(strtol(line, 0, 10));
         CHECK(pid > 1);
         CHECK(kill(pid, SIGKILL) == 0);
         c.Until(API_CONN_NONE);
      }
      CHECK(ResMgr::Set(var, 0, no_value) == 0);
   }
   remove_all(dir);
}

static void test_observers()
{
   test_setting_observer();
   test_session_observer();
   CHECK(api_connection_level(0) == API_CONN_NONE);
   {
      SMTaskRef<FileAccess> local(FileAccess::New("file"));
      CHECK(local != 0 && api_connection_level(local.get()) == API_CONN_NONE);
   }
   test_ftp_level("on");
   test_ftp_level("off");
   test_http_level();
   test_proxy_levels();
   test_ssh_level();
}

// ---------------------------------------------------------------------------
// Setting events through the context
// ---------------------------------------------------------------------------

static void test_context_setting_events()
{
   ApiContext a;
   ApiContext *b = new ApiContext;
   unsigned long long ca = 0, cb = 0;

   // both arguments are checked before either changes anything
   CHECK(a.EnableEvents(0, 0).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(a.EnableEvents(API_EVENT_ALL + 1, 1000).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(a.EnableEvents(API_EVENT_ALL, 249).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(a.EnableEvents(API_EVENT_ALL, 10001).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(a.EnableEvents(API_EVENT_ALL, -1).code == LFTP_API_ERR_INVALID_ARGUMENT);
   CHECK(!a.Events().Wants(API_EVENT_SETTING_CHANGED));
   CHECK(a.EnableEvents(API_EVENT_ALL, 0).ok() && b->EnableEvents(API_EVENT_ALL, 250).ok());

   // settings are per process: every context sees a change
   CHECK(a.SetSetting("net:limit-rate", 0, "1000").ok());
   expect_observed(a.Events(), ca, "set:net:limit-rate;");
   expect_observed(b->Events(), cb, "set:net:limit-rate;");

   ApiSettingMutation items[2];
   items[0].name.set("net:limit-rate");
   items[0].value.set("2000");
   items[1].name.set("net:limit-max");
   items[1].value.set("3000");
   CHECK(a.ApplySettingsBatch(items, 2).ok());
   expect_observed(a.Events(), ca, "set:net:limit-rate;set:net:limit-max;");
   // the second value is refused: the first change and its taking back are both reported
   items[0].value.set("2500");
   items[1].value.set("no number");
   CHECK(a.ApplySettingsBatch(items, 2).code == LFTP_API_ERR_INVALID_ARGUMENT);
   expect_observed(a.Events(), ca, "set:net:limit-rate;");   // the two are one: the last
   CHECK(a.UnsetSetting("net:limit-rate", 0).ok() && a.UnsetSetting("net:limit-max", 0).ok());
   expect_observed(a.Events(), ca, "set:net:limit-rate;set:net:limit-max;");

   // a secret: the name and nothing else (expect_observed() checks that the rest is empty)
   CHECK(a.SetSetting("http:cookie", "sentinel-host", "sid=sentinel-value").ok());
   expect_observed(a.Events(), ca, "set:http:cookie;");
   CHECK(ResMgr::Set("http:cookie", "sentinel-host", static_cast<const char *>(0)) == 0);
   expect_observed(a.Events(), ca, "set:http:cookie;");

   CHECK(ResMgr::Set("net:limit-rate", 0, "4000") == 0);
   ResClient::ReconfigAll(0);
   expect_observed(a.Events(), ca, "set:net:limit-rate;set:;");

   delete b;
   CHECK(ResMgr::Set("net:limit-rate", 0, "5000") == 0);
   expect_observed(a.Events(), ca, "set:net:limit-rate;");

   // a later context sees the changes from its own switch on
   ApiContext c;
   CHECK(c.EnableEvents(API_EVENT_SETTING_CHANGED, 10000).ok() && c.Events().LastSeq() == 0);
   a.DisableEvents();
   const unsigned long long last = a.Events().LastSeq();
   CHECK(ResMgr::Set("net:limit-rate", 0, static_cast<const char *>(0)) == 0);
   CHECK(a.Events().LastSeq() == last && c.Events().LastSeq() == 1);
}

int main(int argc, char **argv)
{
   private_home(argv);
   static char fallback_prog[] = "api-jobs";
   program_name = argc > 0 ? argv[0] : fallback_prog;
   if(argc >= 3 && !strcmp(argv[1], "--mock-sftp"))
      return mock_sftp_main(argv[2]);              // test_observers() runs this program as ssh
   FileAccess::ClassInit();
   // Never touch ~/.local/share/lftp/bookmarks from unit tests.
   CHECK(ResMgr::Set("bmk:auto-sync", 0, "no") == 0);
   CHECK(ResMgr::Set("net:max-retries", 0, "1") == 0);
   CHECK(ResMgr::Set("net:timeout", 0, "20") == 0);
   CHECK(ResMgr::Set("ftp:ssl-allow", 0, "no") == 0);
   CHECK(ResMgr::Set("ftp:use-feat", 0, "no") == 0);
   test_core_jobs();
   test_order_and_copies();
   test_masks_counts_and_errors();
   test_eviction_and_disable();
   test_bytes_and_cuts();
   test_progress();
   test_lost_bound();
   test_one_setting_event_per_name();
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
   test_job_kinds_run_to_done();
   test_failed_job_keeps_its_errors();
   test_sleep_job_uses_the_clock();
   test_ids_bounds_and_refusals();
   test_kill_suspend_resume_release_in_every_state();
   test_waiting_jobs_run_in_order();
   test_a_new_job_does_not_overtake_waiting_ones();
   test_active_job_limit();
   test_parameter_budget();
   test_finished_record_limits();
   test_several_records_go_in_one_walk();
   test_a_later_start_checks_again();
   test_the_end_wins_over_kill_and_suspend();
   test_job_events();
   test_events_name_the_job_type();
   test_suspend_and_kill_with_a_request_in_flight();
   test_progress_events();
   test_a_new_progress_interval_counts_at_once();
   test_operation_wait_helper();
   test_a_verifying_session_makes_jobs_wait();
   test_release_session();
   test_destroyed_with_jobs_in_every_state();
   test_records_and_events_hold_no_password();
   test_item_errors_of_a_jobs_operation_are_masked();
   test_item_errors_from_an_index_and_without_the_session();
   test_a_job_behind_a_verifying_one_starts_at_the_next_tick();
   test_context_session_changes_cancel_jobs();
   test_context_refused_events_keep_the_interval();
   test_a_verifying_login_cancels_jobs();
   test_a_login_masks_the_errors_of_the_old_password();
   test_context_destroyed_with_jobs();
   test_context_wakes_a_blocking_caller();
   test_observers();
   test_context_setting_events();
   test_queues_are_created_listed_and_deleted();
   test_queue_names_hold_no_password();
   test_queue_items_run_in_order();
   test_queue_items_move_delete_and_kill();
   test_a_queue_item_keeps_its_directory();
   test_a_queue_item_changed_in_the_step_of_its_start();
   test_queue_freeze_and_parallel();
   test_queue_goes_on_after_failed_and_cancelled_items();
   test_the_operation_limit_makes_a_queue_wait();
   test_queues_take_turns();
   test_a_verifying_session_holds_back_its_queue();
   test_deleting_a_queue();
   test_release_session_cancels_queue_items();
   test_release_session_gives_the_place_to_another_session();
   test_jobs_of_a_deleted_queue_stay_counted();
   test_queue_limits();
   test_a_queue_of_sleeps_of_zero();
   test_cancelled_queue_items_do_not_push_out_results();
   test_destroyed_with_queue_items_in_every_state();
   test_context_runs_a_queue_for_a_blocking_caller();
   test_schedule_parameters_are_checked();
   test_schedules_are_created_listed_and_deleted();
   test_at_follows_the_wall_clock();
   test_repeat_waits_from_the_end_of_a_run();
   test_repeat_count_and_first_time();
   test_stop_rules();
   test_a_cancelled_run_ends_the_schedule();
   test_a_schedule_stopped_in_the_step_of_a_start_or_end();
   test_deleting_a_schedule();
   test_a_schedule_run_waits_like_a_direct_job();
   test_every_run_checks_again();
   test_a_run_whose_directory_is_gone_or_a_link();
   test_a_schedule_keeps_ten_records();
   test_ended_schedules_stay_until_room_is_needed();
   test_a_schedule_holds_its_parameters_once();
   test_release_session_ends_schedules();
   test_destroyed_with_schedules_in_every_state();
   test_the_limit_of_schedules_with_the_shortest_delay();
   test_runs_of_schedules_are_dropped_first();
   test_the_newest_run_stays();
   test_a_waiting_run_uses_the_turn();
   test_schedules_and_queues_share_the_free_places();
   test_direct_jobs_left_after_the_bound();
   test_random_operations_against_a_model();
   test_context_session_changes_end_schedules();
   test_context_runs_a_repeat_for_a_blocking_caller();
   return 0;
}
