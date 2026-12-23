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
#include <string.h>
#include <time.h>
#include "api/ApiEventBus.h"
#include "api/ApiText.h"

namespace lftp_api {

ApiEvent::ApiEvent()
   : seq(0),
     type(API_EVENT_JOB_CREATED),
     time_ms(0),
     bytes_done(-1),
     bytes_total(-1),
     rate_bps(-1),
     eta_sec(-1),
     items_done(-1),
     items_total(-1)
{
}

ApiEvent::ApiEvent(const ApiEvent &other)
   : seq(other.seq),
     type(other.type),
     time_ms(other.time_ms),
     subject_id(other.subject_id.get()),
     text(other.text.get()),
     bytes_done(other.bytes_done),
     bytes_total(other.bytes_total),
     rate_bps(other.rate_bps),
     eta_sec(other.eta_sec),
     items_done(other.items_done),
     items_total(other.items_total)
{
}

ApiEvent &ApiEvent::operator=(const ApiEvent &other)
{
   if(this != &other) {
      seq = other.seq;
      type = other.type;
      time_ms = other.time_ms;
      subject_id.set(other.subject_id.get());
      text.set(other.text.get());
      bytes_done = other.bytes_done;
      bytes_total = other.bytes_total;
      rate_bps = other.rate_bps;
      eta_sec = other.eta_sec;
      items_done = other.items_done;
      items_total = other.items_total;
   }
   return *this;
}

// At most max bytes of s, without splitting a UTF-8 character.
static void set_cut(xstring_c &out, const char *s, size_t max)
{
   size_t n = strlen(s);
   if(n > max) {
      // a character has at most three continuation bytes
      size_t back = 0;
      while(back < 3 && (static_cast<unsigned char>(s[max - back]) & 0xC0) == 0x80)
         back++;
      n = max - back;
   }
   out.nset(s, static_cast<int>(n));
}

static long long wall_clock_ms()
{
   struct timespec ts;
   if(clock_gettime(CLOCK_REALTIME, &ts) != 0)
      return 0;
   return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

ApiEventBus::ApiEventBus(int events, long long bytes)
   : max_events(events),
     max_bytes(bytes),
     enabled(0),
     last_seq(0),
     oldest(0),
     newest(0),
     stored(0),
     stored_bytes(0)
{
}

ApiEventBus::~ApiEventBus()
{
   while(oldest)
      Unlink(oldest);
}

xmap<ApiEventBus::Node *> *ApiEventBus::OnePerSubject(ApiEventType t)
{
   if(t == API_EVENT_JOB_PROGRESS)
      return &progress;
   return t == API_EVENT_SETTING_CHANGED ? &settings : 0;
}

void ApiEventBus::Unlink(Node *n)
{
   xmap<Node *> *once = OnePerSubject(n->ev.type);
   if(once)
      once->remove(xstring::get_tmp(n->ev.subject_id.get()));
   // by identity, not by a null link: the analyzer can follow this
   if(n == oldest)
      oldest = n->next;
   else
      n->prev->next = n->next;
   if(n == newest)
      newest = n->prev;
   else
      n->next->prev = n->prev;
   stored--;
   stored_bytes -= n->bytes;
   delete n;
}

void ApiEventBus::Evict()
{
   const unsigned long long seq = oldest->ev.seq;
   Unlink(oldest);

   const int runs = gone.count();
   if(runs > 0 && gone[runs - 1].last + 1 == seq) {
      gone[runs - 1].last = seq;
      gone[runs - 1].count++;
      return;
   }
   Run r;
   r.first = r.last = seq;
   r.count = 1;
   gone.append(r);
   if(gone.count() > MAX_RUNS) {
      gone[1].first = gone[0].first;
      gone[1].count += gone[0].count;
      gone.remove(0);
   }
}

ApiStatus ApiEventBus::Enable(unsigned mask)
{
   if(mask == 0 || (mask & ~static_cast<unsigned>(API_EVENT_ALL)) != 0)
      return api_bad_arg("unknown or empty event mask", "mask");
   enabled = mask;
   return ApiStatus::Ok();
}

void ApiEventBus::Disable()
{
   enabled = 0;
   while(oldest)
      Evict();
}

void ApiEventBus::Publish(const ApiEvent &e)
{
   if(!Wants(e.type))
      return;

   Node *n = new Node;
   n->ev.type = e.type;
   n->ev.seq = ++last_seq;
   n->ev.time_ms = wall_clock_ms();
   set_cut(n->ev.subject_id, api_nz(e.subject_id.get()), MAX_SUBJECT);
   set_cut(n->ev.text, api_nz(e.text.get()), MAX_TEXT);
   n->ev.bytes_done = e.bytes_done;
   n->ev.bytes_total = e.bytes_total;
   n->ev.rate_bps = e.rate_bps;
   n->ev.eta_sec = e.eta_sec;
   n->ev.items_done = e.items_done;
   n->ev.items_total = e.items_total;
   n->bytes = static_cast<long long>(sizeof(ApiEvent)) + static_cast<long long>(n->ev.subject_id.length())
              + static_cast<long long>(n->ev.text.length()) + 2;

   xmap<Node *> *once = OnePerSubject(n->ev.type);
   if(once) {
      const xstring &key = xstring::get_tmp(n->ev.subject_id.get());
      Node *replaced = once->lookup(key);
      if(replaced)
         Unlink(replaced);
      once->add(xstring::get_tmp(n->ev.subject_id.get()), n);
   }

   n->next = 0;
   n->prev = newest;
   if(newest)
      newest->next = n;
   else
      oldest = n;
   newest = n;
   stored++;
   stored_bytes += n->bytes;

   while(oldest != newest && (stored > max_events || stored_bytes > max_bytes))
      Evict();
}

ApiStatus ApiEventBus::Read(unsigned long long after_seq, unsigned mask, long max_count, xarray_p<ApiEvent> &out,
                            unsigned long long *next_seq, unsigned long long *lost) const
{
   out.truncate();
   *next_seq = 0;
   *lost = 0;
   if(mask == 0 || (mask & ~static_cast<unsigned>(API_EVENT_ALL)) != 0)
      return api_bad_arg("unknown or empty event mask", "mask");
   if(max_count < 0 || max_count > 10000)
      return api_bad_arg("max_count must be 0 to 10000", "max_count");
   if(after_seq > last_seq)
      return api_bad_arg("cursor is past the last event", "after_seq");
   if(max_count == 0)
      max_count = 1000;

   for(int i = 0; i < gone.count(); i++) {
      const Run &r = gone[i];
      if(after_seq < r.first)
         *lost += r.count;
      else if(after_seq < r.last)
         *lost += r.count < r.last - after_seq ? r.count : r.last - after_seq;
   }

   *next_seq = last_seq;
   for(const Node *n = oldest; n; n = n->next) {
      if(n->ev.seq <= after_seq || !(n->ev.type & mask))
         continue;
      if(out.count() == max_count) {
         *next_seq = out.last()->seq;
         break;
      }
      out.append(new ApiEvent(n->ev));
   }
   return ApiStatus::Ok();
}

} // namespace lftp_api
