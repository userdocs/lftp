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

#ifndef API_CLOCK_H
#define API_CLOCK_H

#include <time.h>

namespace lftp_api {

// The time that jobs run on; a test replaces it.
class ApiClock {
   static long long Read(clockid_t id)
   {
      struct timespec ts;
      if(clock_gettime(id, &ts) != 0)
         return 0;
      return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
   }

public:
   ApiClock() {}
   virtual ~ApiClock() {}
   // CLOCK_MONOTONIC in milliseconds, for durations.
   virtual long long MonotonicMs() const { return Read(CLOCK_MONOTONIC); }
   // Milliseconds since the epoch, for the times that are shown.
   virtual long long WallMs() const { return Read(CLOCK_REALTIME); }
};

} // namespace lftp_api

#endif // API_CLOCK_H
