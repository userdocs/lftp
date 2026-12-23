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

// What a read holds at most before the connection is suspended.
static const int read_buffer_bytes = 65536;

// True when `path`, read from the directory `cwd`, names or passes through an entry
// "~" at the root. A leading "~" is the home, which is the root over HTTP.
static bool passes_root_tilde(const char *cwd, const char *path)
{
   xstring full;
   if(path[0] == '/' || path[0] == '~')
      full.set(path);
   else
      full.vset(cwd, "/", path, NULL);
   const char *p = full.get();
   if(p[0] == '~' && (p[1] == '/' || p[1] == 0))
      p++;
   int depth = 0;
   while(*p) {
      const size_t n = strcspn(p, "/");
      if(n == 2 && p[0] == '.' && p[1] == '.') {
         if(depth > 0)
            depth--;
      } else if(n > 0 && !(n == 1 && p[0] == '.')) {
         if(depth == 0 && n == 1 && p[0] == '~')
            return true;
         depth++;
      }
      p += n;
      if(*p)
         p++;
   }
   return false;
}

// True for an entry of a listing made from lines of text whose type a change must
// not rely on (see FsBackend::SetListForChange).
static bool entry_is_ambiguous(const FileInfo &fi)
{
   if(fi.ambiguous)
      return true;
   const char *name = fi.name;
   if(!name)
      return false;
   if(!fi.TypeIs(FileInfo::SYMLINK) && strstr(name, " -> "))
      return true;
   // A link "x ->" is printed as "x -> -> target" and read as a link "x": whatever has
   // the whole name can be a forged line, and there is no second one to give it away.
   const size_t len = strlen(name);
   if(len >= 3 && !strcmp(name + len - 3, " ->"))
      return true;
   return fi.TypeIs(FileInfo::DIRECTORY) && name[0] == ' ';
}

// A link whose target starts with a newline is printed with nothing after " -> ", and is
// read as a link without a target whose name holds the arrow. The entry that has the name
// before the arrow is then as likely a forged line as the real one.
static void mark_split_links(FileSet &set)
{
   for(int i = 0; i < set.count(); i++) {
      FileInfo *fi = set[i];
      const char *name = fi->name;
      if(!name || !fi->TypeIs(FileInfo::SYMLINK) || fi->Has(FileInfo::SYMLINK_DEF))
         continue;
      // The name can hold arrows of its own: every part before one is doubted.
      for(const char *arrow = strstr(name, " -> "); arrow; arrow = strstr(arrow + 1, " -> ")) {
         fi->ambiguous = true;
         xstring before;
         before.nset(name, static_cast<int>(arrow - name));
         FileInfo *other = set.FindByName(before);
         if(other)
            other->ambiguous = true;
      }
   }
}

// lftp puts "./" before a name that starts with "~". Changing the name in place
// would break the order of the set, so the set is rebuilt from copies.
static FileInfo *plain_copy(const FileInfo &fi)
{
   FileInfo *copy = new FileInfo(fi);
   const char *name = copy->name;
   if(name && !strncmp(name, "./~", 3) && !strchr(name + 2, '/')) {
      xstring plain(name + 2);
      copy->SetName(plain);
   }
   return copy;
}

static bool is_http_family(const char *proto)
{
   return !strcmp(proto, "http") || !strcmp(proto, "https") || !strcmp(proto, "hftp");
}

ApiStatus RemoteFsBackend::CheckAddressable(const char *path, const char *field) const
{
   if(!is_http_family(fa->GetProto()))
      return ApiStatus::Ok();
   if(passes_root_tilde(api_nz(origin.path.get()), path))
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT,
                              "an entry named \"~\" at the root cannot be addressed over HTTP", field);
   return ApiStatus::Ok();
}

RemoteFsBackend::RemoteFsBackend(FileAccess *access)
   : fa(access), ref(access), origin(access->GetCwd()), state(IDLE), was_dir(false), name_from_server(false),
     redirected(false),
     change_next(false), enter_next(false), distrust(false)
{
   // A session opened without the final "/" has a "file" as its directory, and HTTP reads
   // a relative path next to it. From here on that is the directory itself, so that a
   // check, a request and the Destination of a MOVE cannot differ about it. The path the
   // session was opened with stays guarded: SessionCwd().
   if(is_http_family(fa->GetProto()) && origin.is_file) {
      session_cwd.set(origin.path);
      origin.Change(".", false);
      fa->SetCwd(origin);
   }
   // Also when the caller forgot: a hostile listing must not open another site.
   fa->RestrictRedirects();
   // Nor may a name in a FISH listing end it.
   fa->MarkListEnd();
}

RemoteFsBackend::~RemoteFsBackend()
{
   // `info` and `body` first, whatever the member order does: they use the session.
   info.unset();
   body.unset();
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
   const bool for_change = change_next;
   const bool entering = change_next && enter_next;
   change_next = enter_next = false;
   const char *proto = fa->GetProto();
   distrust = for_change && (!strcmp(proto, "ftp") || !strcmp(proto, "ftps") || !strcmp(proto, "fish"));
   fa->RefuseLinks(entering);
   const ApiStatus allowed = CheckAddressable(resolved, "path");
   if(!allowed.ok()) {
      name_from_server = false;
      state = IDLE;
      return allowed;
   }
   fa->SetCwd(origin);
   redirected = false;
   GetFileInfo *g = new GetFileInfo(ref, resolved, itself);
   g->DontPrependPath();
   g->SeeSpecial();
   g->Need(need);
   // With fish:use-list-marker off, what the command line left in the cache may be
   // a listing that a file name has cut short: none of it is read here then.
   g->UseCache(!refresh && !for_change
               && (strcmp(proto, "fish") != 0 || ResMgr::QueryBool("fish:use-list-marker", fa->GetHostName())));
   if(name_from_server && itself)
      g->NameFromServer();
   name_from_server = false;
   info = g;
   state = LISTING;
   was_dir = false;
   return ApiStatus::Ok();
}

ApiStatus RemoteFsBackend::StartRead(const char *resolved, long long offset)
{
   info.unset();
   body.unset();
   result.unset();
   fa->Close();
   fa->RefuseLinks(false);
   state = IDLE;
   if(offset < 0)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "offset is negative", "offset");
   const ApiStatus allowed = CheckAddressable(resolved, "path");
   if(!allowed.ok())
      return allowed;
   xstring parent, leaf;
   fs_split(resolved, parent, leaf);
   if(!fs_name_is_operable(leaf, false))
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "path has no usable file name", "path");
   fa->SetCwd(origin);
   // The directory is entered without a check (nothing is sent for it), and the
   // file is asked for by a plain name: "~bob" is a home directory to a server,
   // and "bm:x" a bookmark to lftp, so such a name gets "./" in front.
   if(parent.length() > 0)
      fa->Chdir(parent, false);
   xstring name;
   fs_join("", leaf, name);
   fa->Open(name, FileAccess::RETRIEVE, offset);
   IOBufferFileAccess *b = new IOBufferFileAccess(ref);
   b->SetMaxBuffered(read_buffer_bytes);
   body = b;
   state = READING;
   return ApiStatus::Ok();
}

ApiStatus RemoteFsBackend::StartMutation(const FsMutation &m)
{
   info.unset();
   body.unset();
   result.unset();
   fa->Close();
   state = IDLE;
   if(!api_has(m.path))
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "path is empty", "path");
   ApiStatus allowed = CheckAddressable(m.path, "path");
   if(allowed.ok() && m.kind == FsMutation::RENAME && api_has(m.path2))
      allowed = CheckAddressable(m.path2, "to");
   if(!allowed.ok())
      return allowed;
   fa->SetCwd(origin);
   // A server's chmod follows a symbolic link, whatever a listing said before.
   fa->RefuseLinks(m.kind == FsMutation::CHANGE_MODE);
   // mv and ln put the entry inside a target that is a directory or a link to one.
   const bool makes_target = m.kind == FsMutation::RENAME || m.kind == FsMutation::HARD_LINK
                             || m.kind == FsMutation::SYM_LINK;
   fa->GuardTarget(!makes_target ? FileAccess::GUARD_NONE
                   : m.kind == FsMutation::RENAME && m.replace ? FileAccess::GUARD_PLAIN_FILE
                   : FileAccess::GUARD_ABSENT);
   switch(m.kind) {
   case FsMutation::MAKE_DIR:
      fa->Mkdir(m.path, m.parents);
      break;
   case FsMutation::REMOVE_FILE:
   case FsMutation::REMOVE_DIR:
   case FsMutation::CHANGE_MODE: {
      // As FinderJob does: go into the directory without a check (nothing is sent
      // for it) and act on the plain name. "~bob" is a home directory to a server
      // and "bm:x" a bookmark to lftp, so such a name gets "./" in front.
      xstring parent, leaf;
      fs_split(m.path, parent, leaf);
      if(!fs_name_is_operable(leaf, false))
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "path has no usable file name", "path");
      if(parent.length() > 0)
         fa->Chdir(parent, false);
      xstring name;
      fs_join("", leaf, name);
      if(m.kind == FsMutation::REMOVE_FILE)
         fa->Remove(name);
      else if(m.kind == FsMutation::REMOVE_DIR)
         fa->RemoveDir(name);
      else
         fa->Chmod(name, static_cast<int>(m.mode & 07777));
      break;
   }
   case FsMutation::RENAME:
   case FsMutation::HARD_LINK:
   case FsMutation::SYM_LINK:
      if(!api_has(m.path2))
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "second path is empty", "path");
      fa->Open2(m.path, m.path2,
                m.kind == FsMutation::RENAME ? FileAccess::RENAME
                : m.kind == FsMutation::HARD_LINK ? FileAccess::LINK : FileAccess::SYMLINK);
      break;
   default:
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "unknown change");
   }
   state = CHANGING;
   return ApiStatus::Ok();
}

void RemoteFsBackend::FailRead()
{
   xstring_c text;
   api_redact_error_text(body.get() ? api_nz(body->ErrorText()) : "", fa->GetPassword(), text);
   last_error = ApiStatus::Error(api_map_access_error(fa->GetErrorCode()),
                                 text.get() && *text.get() ? text.get() : "reading the file failed");
   body.unset();
   state = FAILED;
}

fs_poll_t RemoteFsBackend::Poll(ApiStatus *error)
{
   switch(state) {
   case READY:
   case CHANGED:
      return FS_READY;
   case CHANGING: {
      const int res = fa->Done();
      if(res == FileAccess::IN_PROGRESS)
         return FS_PENDING;
      if(res < 0) {
         // The text first: Close() clears it.
         xstring_c text;
         // Only the guard on a target answers with this. Read before the text is redacted: a
         // password may be a part of it.
         const bool exists = res == FileAccess::NO_ACCESS && strstr(fa->StrError(res), LFTP_TARGET_REFUSED);
         // An HTTP server answers 412 to a MOVE with "Overwrite: F" when the target is there,
         // its one condition. The status follows the prefix that StrError() translates. Core sends
         // a MOVE again when its answer is lost, so the target can also be the moved file.
         const char *prefix = _("Access failed: ");
         const char *status = res == FileAccess::NO_ACCESS ? fa->StrError(res) : "";
         const bool refused_move = !strncmp(status, prefix, strlen(prefix))
                                   && !strncmp(status + strlen(prefix), "412 ", 4) && is_http_family(fa->GetProto())
                                   && fa->TargetGuard() == FileAccess::GUARD_ABSENT;
         api_redact_error_text(fa->StrError(res), fa->GetPassword(), text);
         last_error = ApiStatus::Error(exists || refused_move ? LFTP_API_ERR_CONFLICT : api_map_access_error(res),
                                       refused_move ? "the target exists; if the connection was lost during the move, "
                                                      "it can be the moved file: look at the source"
                                       : text.get() && *text.get() ? text.get() : "the change failed");
         fa->Close();
         state = FAILED;
         *error = last_error;
         return FS_FAILED;
      }
      fa->Close();
      state = CHANGED;
      return FS_READY;
   }
   case READING:
      if(body.get() && body->Error())
         FailRead();
      else
         return FS_READY;
      *error = last_error;
      return FS_FAILED;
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
      redirected = info->ErrorCode() == FileAccess::FILE_MOVED;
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

bool RemoteFsBackend::Busy() const
{
   switch(state) {
   case LISTING:
      return !info.get_non_const()->Done() && !info.get_non_const()->Error();
   case CHANGING:
      return fa.get_non_const()->Done() == FileAccess::IN_PROGRESS;
   case READING:
      // A full buffer stays full until somebody reads it.
      return body.get() && !body->Error() && !body->Eof() && body->Size() < read_buffer_bytes;
   default:
      return false;
   }
}

FileSet *RemoteFsBackend::TakeList(bool *was_directory)
{
   if(was_directory)
      *was_directory = was_dir;
   if(state != READY || !result.get())
      return 0;
   FileSet *out = new FileSet;
   for(int i = 0; i < result->count(); i++)
      out->Add(plain_copy(*(*result)[i]));
   // The FIFOs, sockets and devices of the listing, which lftp keeps beside it.
   const FileSet *special = result->GetSpecial();
   for(int i = 0; special && i < special->count(); i++) {
      FileInfo *copy = plain_copy(*(*special)[i]);
      FileInfo *other = out->FindByName(copy->name);
      if(other) {
         other->ambiguous = true;   // one name twice
         delete copy;
      } else if(!strcmp(copy->name, ".") || !strcmp(copy->name, "..")) {
         delete copy;   // never such a thing, and "." says that a listing was read
      } else {
         out->Add(copy);
      }
   }
   if(distrust)
      mark_split_links(*out);
   for(int i = 0; i < out->count(); i++) {
      FileInfo *fi = (*out)[i];
      if(fi->special && !fi->Has(FileInfo::TYPE))
         fi->defined &= ~FileInfo::SIZE;   // nothing that could be read or counted
      if(distrust && entry_is_ambiguous(*fi))
         fi->SetType(FileInfo::UNKNOWN);
   }
   result.unset();
   return out;
}

int RemoteFsBackend::Read(char *buf, int size, bool *eof)
{
   if(eof)
      *eof = false;
   if(state != READING || !body.get()) {
      if(state != FAILED) {
         last_error = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no file is open");
         state = FAILED;
      }
      return -1;
   }
   // An error wins over bytes that came before it: the file is not whole.
   if(body->Error()) {
      FailRead();
      return -1;
   }
   const char *data = 0;
   int len = 0;
   body->Get(&data, &len);
   if(len > 0) {
      if(len > size)
         len = size;
      memcpy(buf, data, static_cast<size_t>(len));
      body->Skip(len);
      return len;
   }
   if(!data && eof)
      *eof = true;   // the end of the file
   return 0;
}

void RemoteFsBackend::Abort()
{
   info.unset();
   body.unset();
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
   // Whoever gets it next asks for itself.
   fa->MarkListEnd(false);
   fa->RefuseLinks(false);
   fa->GuardTarget(FileAccess::GUARD_NONE);
   return fa.borrow();
}

} // namespace lftp_api
