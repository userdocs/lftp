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

#ifndef API_JOB_REC_H
#define API_JOB_REC_H

// Internal: the record of a job, for the files that make up JobQueueService.

#include "api/JobQueueService.h"

namespace lftp_api {

// The numbers that a progress event carries, to see whether one changed.
struct ApiJobNumbers {
   long long items_ok, items_failed, bytes_done, bytes_total, rate_bps, eta_sec;
   void Take(const ApiJobInfo &i)
   {
      items_ok = i.items_ok;
      items_failed = i.items_failed;
      bytes_done = i.bytes_done;
      bytes_total = i.bytes_total;
      rate_bps = i.rate_bps;
      eta_sec = i.eta_sec;
   }
   bool Differs(const ApiJobInfo &i) const
   {
      return items_ok != i.items_ok || items_failed != i.items_failed || bytes_done != i.bytes_done
             || bytes_total != i.bytes_total || rate_bps != i.rate_bps || eta_sec != i.eta_sec;
   }
};

// The type text of an action's jobs and schedules.
const char *api_action_type_name(lftp_api_action_kind_t kind);

struct ApiJobRec {
   ApiJobInfo info;
   ApiActionRef action;                   // until the job ends
   RefArray<ApiFsItemError> errors;       // not xarray_p: see FsOperation
   xlist<ApiJobRec> all_node;
   xlist<ApiJobRec> node;                 // in pending, a queue's items, active, finished or unstarted
   ApiQueue *queue;                       // of a queue's item, waiting or active; 0 once it is gone
   ApiSchedule *schedule;                 // of a schedule's run; 0 once that is gone
   xlist<ApiJobRec> sched_node;           // in the schedule's finished records
   bool live;                             // counts in live_jobs: not an item that waits, not ended
   long failed_seen;                      // items_failed when the errors were last taken
   long long sleep_left_ms;               // suspended sleep
   long long sleep_end_ms;                // running sleep, monotonic
   long long sample_ms;                   // earliest next progress event
   ApiJobNumbers sent;                    // at the start or in the last progress event
   long long bytes;                       // of a finished record

   ApiJobRec() : all_node(this), node(this), queue(0), schedule(0), sched_node(this), live(false),
      failed_seen(0), sleep_left_ms(0), sleep_end_ms(0), sample_ms(0), bytes(0)
   {
      sent.Take(info);
   }
   bool IsFinal() const
   {
      return info.state == LFTP_API_JOB_DONE || info.state == LFTP_API_JOB_FAILED
             || info.state == LFTP_API_JOB_CANCELLED;
   }
   bool IsSleep() const { return info.kind == LFTP_API_ACTION_SLEEP; }
};

} // namespace lftp_api

#endif // API_JOB_REC_H
