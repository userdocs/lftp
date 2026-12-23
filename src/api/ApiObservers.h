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

#ifndef API_OBSERVERS_H
#define API_OBSERVERS_H

#include "api/ApiEventBus.h"
#include "Ref.h"
#include "ResMgr.h"
#include "xarray.h"
#include "xstring.h"

class FileAccess;

namespace lftp_api {

// The two sources of events that are not jobs: settings and connections.

// SETTING_CHANGED for every change that ResMgr announces. The event holds the
// setting's full name in subject_id and nothing else: never the value or the
// closure. An announcement without a known name ("anything may have changed")
// has an empty subject_id. Settings are per process, so every observer sees
// every change.
class ApiSettingObserver : public ResClient {
   ApiEventBus &events;

   ApiSettingObserver(const ApiSettingObserver &);
   ApiSettingObserver &operator=(const ApiSettingObserver &);

protected:
   // Comes in the middle of anything: it publishes and does nothing else.
   void Reconfig(const char *name);

public:
   explicit ApiSettingObserver(ApiEventBus &bus) : events(bus) {}
};

enum ApiConnLevel {   // in this order: the best of several objects is the highest
   API_CONN_NONE,       // not connected, or certainly not logged in
   API_CONN_UNSURE,     // connected, and the public functions do not tell whether logged in
   API_CONN_LOGGED_IN   // connected and logged in; for HTTP: the socket is open
};

// The level of this object's own connection. Reads only: it calls no Do(),
// opens nothing and takes no connection over. NULL, file: and protocols it
// does not know are NONE.
//
// ftp, ftps: LOGGED_IN while the control connection is idle with every reply
// received, or data is moving. A command in flight is UNSURE: PASS may still be
// unanswered there, so UNSURE must never raise a level.
// sftp, fish: LOGGED_IN once the server has answered the protocol's greeting.
// http, https, and hftp without a user name: there is no login. LOGGED_IN is an
// open socket after a successful connect; for https that is before the TLS
// handshake ends, and NONE while a proxy has not answered CONNECT.
// hftp with a user name: the proxy logs in. LOGGED_IN only while the data of an
// accepted request arrives, else UNSURE: an idle connection does not tell, so
// such a session may never be reported as connected.
ApiConnLevel api_connection_level(const FileAccess *fa);

// SESSION_CONNECTED and SESSION_DISCONNECTED from the levels that the caller
// gathers, once per step:
//    if(o.Begin()) { o.See(id, level) for every object of every session; o.End(); }
// A session may be seen several times in one look (itself, its idle worker, its
// operations): the highest level counts, so a connection that moves between
// them shows no change. UNSURE keeps what was reported before. A session that
// is not seen is gone.
class ApiSessionObserver {
   struct Session {
      xstring_c id;
      ApiConnLevel seen;   // in this look
      bool connected;      // the level after the last look
      bool told;           // a reader that wants SESSION_CONNECTED got it
   };
   ApiEventBus &events;
   RefArray<Session> sessions;
   unsigned long long looks;
   bool looking;

   ApiSessionObserver(const ApiSessionObserver &);
   ApiSessionObserver &operator=(const ApiSessionObserver &);

   void Publish(ApiEventType type, const char *session_id);

public:
   explicit ApiSessionObserver(ApiEventBus &bus) : events(bus), looks(0), looking(false) {}

   // False while neither event type is recorded: then nothing is gathered or
   // compared, the caller asks for no wake-up, and what was known is forgotten.
   bool Begin();
   void See(const char *session_id, ApiConnLevel level);
   void End();   // compares and publishes

   // The reader lost what it knew (recording was switched off and on between
   // two looks): the next look reports every connected session again.
   void Restart() { sessions.truncate(); }

   unsigned long long Looks() const { return looks; }   // comparisons made
   int Tracked() const { return sessions.count(); }     // sessions remembered
};

} // namespace lftp_api

#endif // API_OBSERVERS_H
