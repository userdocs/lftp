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
#include "api/RemoteFsBackend.h"
#include "api/ApiText.h"
#include "api/FsPath.h"

namespace lftp_api {

RemoteFsBackend::RemoteFsBackend(FileAccess *access)
   : fa(access), ref(access), origin(access->GetCwd()), state(IDLE), was_dir(false)
{
   // Also when the caller forgot: a hostile listing must not open another site.
   fa->RestrictRedirects();
}

RemoteFsBackend::~RemoteFsBackend()
{
   // `info` first, whatever the member order does: it uses the session.
   info.unset();
}

ApiStatus RemoteFsBackend::Resolve(const char *operand, bool /*follow_leaf*/, xstring *resolved)
{
   const char *op = operand ? operand : "";
   ApiStatus st = fs_check_operand(op, false, "path");
   if(!st.ok())
      return st;
   resolved->set(*op ? op : ".");
   return ApiStatus::Ok();
}

ApiStatus RemoteFsBackend::StartList(const char *resolved, bool itself, bool refresh, unsigned need)
{
   info.unset();
   result.unset();
   fa->Close();
   fa->SetCwd(origin);
   GetFileInfo *g = new GetFileInfo(ref, resolved, itself);
   g->DontPrependPath();
   g->Need(need);
   g->UseCache(!refresh);
   info = g;
   state = LISTING;
   was_dir = false;
   return ApiStatus::Ok();
}

ApiStatus RemoteFsBackend::StartRead(const char * /*resolved*/, long long /*offset*/)
{
   return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "reading remote files is not supported yet");
}

ApiStatus RemoteFsBackend::StartMutation(const FsMutation & /*m*/)
{
   return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "changing remote files is not supported yet");
}

fs_poll_t RemoteFsBackend::Poll(ApiStatus *error)
{
   switch(state) {
   case READY:
      return FS_READY;
   case FAILED:
      *error = last_error;
      return FS_FAILED;
   case IDLE:
      *error = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no listing was started");
      return FS_FAILED;
   case LISTING:
      break;
   }
   if(info->Error()) {
      xstring_c text;
      api_redact_error_text(api_nz(info->ErrorText()), fa->GetPassword(), text);
      last_error = ApiStatus::Error(api_map_access_error(info->ErrorCode()),
                                    text.get() && *text.get() ? text.get() : "listing failed");
      info.unset();
      state = FAILED;
      *error = last_error;
      return FS_FAILED;
   }
   if(!info->Done())
      return FS_PENDING;
   was_dir = info->WasDirectory();
   result = info->GetResult();
   info.unset();
   if(!result.get())
      result = new FileSet;
   state = READY;
   return FS_READY;
}

FileSet *RemoteFsBackend::TakeList(bool *was_directory)
{
   if(was_directory)
      *was_directory = was_dir;
   if(state != READY || !result.get())
      return 0;
   // lftp puts "./" before a name that starts with "~". Changing the name in
   // place would break the order of the set, so the set is rebuilt.
   FileSet *out = new FileSet;
   for(int i = 0; i < result->count(); i++) {
      FileInfo *copy = new FileInfo(*(*result)[i]);
      const char *name = copy->name;
      if(name && !strncmp(name, "./~", 3) && !strchr(name + 2, '/')) {
         xstring plain(name + 2);
         copy->SetName(plain);
      }
      out->Add(copy);
   }
   result.unset();
   return out;
}

int RemoteFsBackend::Read(char * /*buf*/, int /*size*/, bool *eof)
{
   if(eof)
      *eof = true;
   return 0;
}

void RemoteFsBackend::Abort()
{
   info.unset();
   result.unset();
   state = IDLE;
   if(fa.get())
      fa->Close();
}

void RemoteFsBackend::GetLocation(xstring_c *cwd, xstring_c *home) const
{
   if(cwd)
      cwd->set(api_nz(fa->GetCwd().path.get()));
   if(home)
      home->set(api_nz(fa->GetHome()));
}

FileAccess *RemoteFsBackend::TakeAccess()
{
   Abort();
   // A full buffer of an IOBufferFileAccess leaves the connection suspended.
   fa->ResumeSlave();
   return fa.borrow();
}

} // namespace lftp_api
