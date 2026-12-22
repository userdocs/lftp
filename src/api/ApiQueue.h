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

#ifndef API_QUEUE_H
#define API_QUEUE_H

#include "xlist.h"
#include "xstring.h"

namespace lftp_api {

struct ApiJobRec;

// A copy of one queue.
struct ApiQueueInfo {
   xstring_c id, name;
   bool frozen;
   int parallel;
   long waiting, active;         // items not started; running and suspended jobs
   ApiQueueInfo();
   ApiQueueInfo(const ApiQueueInfo &other);
   ApiQueueInfo &operator=(const ApiQueueInfo &other);
};

// A typed queue (design D1): its settings and the records of its waiting items
// in order. The records, and everything that happens to them, are
// JobQueueService's. One more, without an id, stands for the direct jobs in the
// order of the turns.
struct ApiQueue {
   xstring_c id, name;
   bool frozen;
   int parallel;
   long waiting, active;         // as in ApiQueueInfo
   bool held;                    // in one Tick(): the head waits for its session's verification
   xlist_head<ApiJobRec> items;  // the waiting ones, in order
   xlist<ApiQueue> turn;         // the one that started a job longest ago is first

   ApiQueue();
   // Puts the item before the one at `position`; -1 or past the end: at the end.
   void Insert(xlist<ApiJobRec> &node, long position);
   void Remove(xlist<ApiJobRec> &node);      // an item of this queue
   bool CanStart() const { return !frozen && waiting > 0 && active < parallel; }
   void GetInfo(ApiQueueInfo *out) const;

private:
   ApiQueue(const ApiQueue &);
   ApiQueue &operator=(const ApiQueue &);
};

} // namespace lftp_api

#endif // API_QUEUE_H
