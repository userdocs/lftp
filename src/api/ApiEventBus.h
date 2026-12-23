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

#ifndef API_EVENT_BUS_H
#define API_EVENT_BUS_H

#include "api/ApiStatus.h"
#include "xarray.h"
#include "xmap.h"
#include "xstring.h"

namespace lftp_api {

enum ApiEventType {   // bits of a mask
   API_EVENT_JOB_CREATED = 1 << 0,
   API_EVENT_JOB_STATE_CHANGED = 1 << 1,
   API_EVENT_JOB_PROGRESS = 1 << 2,
   API_EVENT_JOB_COMPLETED = 1 << 3,
   API_EVENT_JOB_FAILED = 1 << 4,
   API_EVENT_QUEUE_UPDATED = 1 << 5,
   API_EVENT_SETTING_CHANGED = 1 << 6,
   API_EVENT_SESSION_CONNECTED = 1 << 7,
   API_EVENT_SESSION_DISCONNECTED = 1 << 8,
   API_EVENT_ALL = (1 << 9) - 1
};

struct ApiEvent {
   unsigned long long seq;       // set by Publish()
   ApiEventType type;
   long long time_ms;            // set by Publish(): wall clock, ms since the epoch
   xstring_c subject_id;         // job, queue or session id, or the setting's name
   xstring_c text;               // state name or error text; already redacted by the publisher
   xstring_c job_type;           // of a job event: the record's type; else empty
   long long bytes_done, bytes_total, rate_bps, eta_sec, items_done, items_total;   // -1: unknown

   ApiEvent();
   ApiEvent(const ApiEvent &other);
   ApiEvent &operator=(const ApiEvent &other);
};

// A bounded list of events that the caller reads with a cursor. No callbacks.
// Nothing is stored until Enable(). The oldest events go when more than
// max_events are stored or they take more than max_bytes (the newest one always
// stays). At most one JOB_PROGRESS event per subject_id is stored, and at most
// one SETTING_CHANGED per setting name: the newest, with its own number, so that
// a setting that changes all the time does not push out the other events.
//
// `lost` of Read() is the number of events after the cursor that the limits
// evicted or Disable() dropped. Replaced events are not counted. The sequence
// numbers of the gone events are kept as at most MAX_RUNS runs of consecutive
// numbers; replaced events split runs. Past that the two
// oldest runs are merged, and for a cursor inside a merged run `lost` is an
// upper bound (never less than the true number). It is exact for a cursor before
// such a run or after it.
class ApiEventBus {
   ApiEventBus(const ApiEventBus &);
   ApiEventBus &operator=(const ApiEventBus &);

   enum { MAX_RUNS = 1024, MAX_TEXT = 1024, MAX_SUBJECT = 256 };

   struct Node {
      ApiEvent ev;
      long long bytes;
      Node *prev, *next;
   };
   struct Run {
      unsigned long long first, last, count;
   };

   const int max_events;
   const long long max_bytes;
   unsigned enabled;               // mask; 0: nothing is stored
   unsigned long long last_seq;
   Node *oldest, *newest;          // in order of seq
   int stored;
   long long stored_bytes;
   xmap<Node *> progress;          // subject_id to its stored JOB_PROGRESS
   xmap<Node *> settings;          // setting name to its stored SETTING_CHANGED
   xarray<Run> gone;               // oldest first

   // The map of a type that is stored once per subject_id, else 0.
   xmap<Node *> *OnePerSubject(ApiEventType t);
   void Unlink(Node *n);           // and delete
   void Evict();                   // the oldest, remembered in `gone`

public:
   explicit ApiEventBus(int max_events = 4096, long long max_bytes = 4LL * 1024 * 1024);
   ~ApiEventBus();

   // 0 or unknown bits: INVALID_ARGUMENT, nothing changes. Replaces the mask.
   ApiStatus Enable(unsigned mask);
   // Drops all stored events; sequence numbers go on.
   void Disable();
   // Publishers ask first, so a disabled bus costs nothing.
   bool Wants(ApiEventType t) const { return (enabled & t) != 0; }
   // Ignored unless Wants(e.type). Stores a copy, with text cut to 1024 bytes
   // and subject_id to 256.
   void Publish(const ApiEvent &e);
   // Copies of the events with seq > after_seq whose type is in mask, oldest
   // first. max_count 0: 1000; more than 10 000 or negative: INVALID_ARGUMENT,
   // as are mask 0, unknown bits and a cursor above LastSeq(). The outputs are
   // emptied on every error. next_seq is the cursor for the next call.
   ApiStatus Read(unsigned long long after_seq, unsigned mask, long max_count, xarray_p<ApiEvent> &out,
                  unsigned long long *next_seq, unsigned long long *lost) const;

   int Count() const { return stored; }
   long long BytesInUse() const { return stored_bytes; }
   unsigned long long LastSeq() const { return last_seq; }
};

} // namespace lftp_api

#endif // API_EVENT_BUS_H
