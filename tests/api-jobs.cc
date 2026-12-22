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
#include <time.h>
#include "lftp/api.h"
#include "api/ApiEventBus.h"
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

int main()
{
   test_order_and_copies();
   test_masks_counts_and_errors();
   test_eviction_and_disable();
   test_bytes_and_cuts();
   test_progress();
   test_lost_bound();
   test_random_against_model();
   return 0;
}
