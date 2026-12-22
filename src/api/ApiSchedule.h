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

#ifndef API_SCHEDULE_H
#define API_SCHEDULE_H

#include "lftp/api.h"
#include "api/ApiAction.h"
#include "api/ApiStatus.h"
#include "xlist.h"
#include "xstring.h"

namespace lftp_api {

struct ApiJobRec;

// When a `repeat` ends by the result of a run. lftp_api_repeat_stop_t has the
// same values.
enum ApiRepeatStop {
   API_REPEAT_ALWAYS = 0,         // not by a result
   API_REPEAT_UNTIL_OK = 1,       // after a run that is DONE
   API_REPEAT_WHILE_OK = 2        // after a run that FAILED
};

struct ApiScheduleParams {
   bool repeat;                   // false: `at`, one run
   long long at_sec;              // at: seconds since the epoch; repeat: 0, or the time of the first run
   long long delay_ms;            // repeat: 100 ms to 365 days, from the end of a run to the next
   long max_count;                // repeat: 0 no limit
   ApiRepeatStop stop;
   ApiScheduleParams() : repeat(false), at_sec(0), delay_ms(0), max_count(0), stop(API_REPEAT_ALWAYS) {}
};

// A copy of one schedule.
struct ApiScheduleInfo {
   xstring_c id, type, label, session_id;
   ApiScheduleParams params;
   long runs;                     // jobs made
   xstring_c last_job_id;         // "" before the first; its record may be gone
   int last_state;                // lftp_api_job_state_t of that job; -1: no run yet
   long long next_run_ms;         // wall clock; -1: a run is going on or waits, or it ended
   bool ended;
   ApiScheduleInfo();
   ApiScheduleInfo(const ApiScheduleInfo &other);
   ApiScheduleInfo &operator=(const ApiScheduleInfo &other);
};

// One `at` or `repeat` (design D7): its parameters, its action and the time of
// its next run. The runs, their records and the lists are JobQueueService's.
// `at` and the first run of a `repeat` with a time follow the wall clock, the
// delay of `repeat` the monotonic one.
struct ApiSchedule {
   enum { KEPT_RUNS = 10 };       // finished records of one schedule

   xstring_c id, type, label, session_id;
   ApiScheduleParams params;
   ApiActionRef action;           // until it ends
   long runs;
   xstring_c last_job_id;
   int last_state;                // of the last run once it is over
   ApiJobRec *run;                // the run that has not ended, or 0
   bool ended;
   bool by_wall;                  // the next run is at params.at_sec
   long long due_ms;              // else at this monotonic time
   xlist_head<ApiJobRec> finished;    // its finished records that are left, in order of end
   int kept;
   xlist<ApiSchedule> node;       // idle or ended; in neither while a run goes on

   ApiSchedule();
   // INVALID_ARGUMENT for a value out of range and for a field of `repeat` in `at`.
   static ApiStatus Check(const ApiScheduleParams &p);
   // Milliseconds until the next run is due, 0: it is. At most a minute for a
   // time of the wall clock: a clock that is set wakes nobody.
   long long LeftMs(long long mono, long long wall) const;
   // Whether another run follows the one that ended in `state`.
   bool RunsAgain(lftp_api_job_state_t state) const;
   // room: a job can be made now.
   void GetInfo(ApiScheduleInfo *out, long long mono, long long wall, bool room) const;

private:
   ApiSchedule(const ApiSchedule &);
   ApiSchedule &operator=(const ApiSchedule &);
};

} // namespace lftp_api

#endif // API_SCHEDULE_H
