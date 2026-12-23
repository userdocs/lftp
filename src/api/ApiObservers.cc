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
#include "api/ApiObservers.h"
#include "api/ApiText.h"
#include "FileAccess.h"

namespace lftp_api {

void ApiSettingObserver::Reconfig(const char *name)
{
   if(!events.Wants(API_EVENT_SETTING_CHANGED))
      return;
   ApiEvent e;
   e.type = API_EVENT_SETTING_CHANGED;
   // only the name of a declared setting goes into the event
   if(name && ResType::types_by_name && ResType::types_by_name->lookup(name))
      e.subject_id.set(name);
   events.Publish(e);
}

static bool status_is(const char *status, const char *text)
{
   return !strcmp(status, text);
}

ApiConnLevel api_connection_level(const FileAccess *fa)
{
   if(!fa)
      return API_CONN_NONE;
   const int level = fa->IsConnected();
   if(level <= 0)
      return API_CONN_NONE;

   // Only virtual and inline members are used: with --with-modules the
   // protocol classes are not linked in. CurrentStatus() and GetErrorCode()
   // are not declared const, but they only read.
   FileAccess *f = const_cast<FileAccess *>(fa);
   const char *proto = fa->GetProto();

   // With a user name the proxy logs in to the server, and an open socket to the
   // proxy says nothing about that. Only an answer whose data arrives does.
   if(!strcmp(proto, "hftp") && api_has(fa->GetUser())) {
      if(level < 2)
         return API_CONN_NONE;
      return status_is(f->CurrentStatus(), _("Receiving data")) && f->GetErrorCode() == FA::OK
             ? API_CONN_LOGGED_IN : API_CONN_UNSURE;
   }

   if(!strcmp(proto, "http") || !strcmp(proto, "https") || !strcmp(proto, "hftp"))
      return level >= 2 ? API_CONN_LOGGED_IN : API_CONN_NONE;   // 1: connecting

   if(!strcmp(proto, "sftp") || !strcmp(proto, "fish")) {
      // 1: the program starts; "Connecting...": no greeting from the server yet
      if(level < 2 || status_is(f->CurrentStatus(), _("Connecting...")))
         return API_CONN_NONE;
      return API_CONN_LOGGED_IN;
   }

   if(!strcmp(proto, "ftp") || !strcmp(proto, "ftps")) {
      if(f->GetErrorCode() == FA::LOGIN_FAILED)
         return API_CONN_NONE;
      const char *s = f->CurrentStatus();
      if(status_is(s, _("Connecting...")) || status_is(s, _("Connected"))
      || status_is(s, _("TLS negotiation...")) || status_is(s, _("Logging in...")))
         return API_CONN_NONE;
      // no reply outstanding, or a data connection, which needs a login
      if(status_is(s, _("Connection idle")) || status_is(s, _("Sending data"))
      || status_is(s, _("Receiving data")) || status_is(s, _("Sending data/TLS"))
      || status_is(s, _("Receiving data/TLS")))
         return API_CONN_LOGGED_IN;
      return API_CONN_UNSURE;
   }
   return API_CONN_NONE;
}

void ApiSessionObserver::Publish(ApiEventType type, const char *session_id)
{
   ApiEvent e;
   e.type = type;
   e.subject_id.set(session_id);
   events.Publish(e);
}

bool ApiSessionObserver::Begin()
{
   looking = events.Wants(API_EVENT_SESSION_CONNECTED) || events.Wants(API_EVENT_SESSION_DISCONNECTED);
   if(!looking) {
      sessions.truncate();
      return false;
   }
   for(int i = 0; i < sessions.count(); i++)
      sessions[i]->seen = API_CONN_NONE;
   return true;
}

void ApiSessionObserver::See(const char *session_id, ApiConnLevel level)
{
   if(!looking || level == API_CONN_NONE)
      return;   // the same as not seen
   for(int i = 0; i < sessions.count(); i++) {
      Session *s = sessions[i].get_non_const();
      if(s->id.eq(session_id)) {
         if(s->seen < level)
            s->seen = level;
         return;
      }
   }
   Session *s = new Session;
   s->id.set(session_id);
   s->seen = level;
   s->connected = false;
   s->told = false;
   sessions.append(s);
}

void ApiSessionObserver::End()
{
   if(!looking)
      return;
   looking = false;
   looks++;
   int i = 0;
   while(i < sessions.count()) {
      Session *s = sessions[i].get_non_const();
      if(s->seen == API_CONN_LOGGED_IN || (s->seen == API_CONN_UNSURE && s->connected)) {
         s->connected = true;
         if(!events.Wants(API_EVENT_SESSION_CONNECTED))
            s->told = false;
         else if(!s->told) {
            Publish(API_EVENT_SESSION_CONNECTED, s->id);
            s->told = true;
         }
         i++;
         continue;
      }
      if(s->connected)
         Publish(API_EVENT_SESSION_DISCONNECTED, s->id);
      sessions.remove(i);
   }
}

} // namespace lftp_api
