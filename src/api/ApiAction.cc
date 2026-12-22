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
#include "api/ApiAction.h"
#include "api/ApiText.h"

namespace lftp_api {

namespace {

const size_t max_label_bytes = 256;
// Operands that a label names; the rest are counted.
const size_t label_operands = 2;

// Every pointer of the parameters of a file system action.
struct ActionStrings {
   const char **text[2];
   int texts;
   const char *const **list;     // 0: the kind has no array
   size_t count;
};

void find_strings(lftp_api_action_t &a, ActionStrings *s)
{
   s->texts = 0;
   s->list = 0;
   s->count = 0;
   switch(a.kind) {
   case LFTP_API_ACTION_FS_MKDIR:
   case LFTP_API_ACTION_FS_RMDIR:
      s->list = &a.params.paths.paths;
      s->count = a.params.paths.path_count;
      break;
   case LFTP_API_ACTION_FS_RM:
      s->list = &a.params.rm.paths;
      s->count = a.params.rm.path_count;
      break;
   case LFTP_API_ACTION_FS_CHMOD:
      s->list = &a.params.chmod.paths;
      s->count = a.params.chmod.path_count;
      s->text[s->texts++] = &a.params.chmod.mode;
      break;
   case LFTP_API_ACTION_FS_MMV:
      s->list = &a.params.mmv.patterns;
      s->count = a.params.mmv.pattern_count;
      s->text[s->texts++] = &a.params.mmv.dest_dir;
      break;
   case LFTP_API_ACTION_FS_MV:
      s->text[s->texts++] = &a.params.mv.from;
      s->text[s->texts++] = &a.params.mv.to;
      break;
   case LFTP_API_ACTION_FS_LN:
      s->text[s->texts++] = &a.params.ln.target;
      s->text[s->texts++] = &a.params.ln.link_path;
      break;
   case LFTP_API_ACTION_SLEEP:
      break;
   }
}

size_t stored_bytes(const char *s)
{
   return s ? strlen(s) + 1 : 0;
}

// Reads one UTF-8 character at s (not at its end). Returns its length, or 0
// for bytes that are not valid UTF-8.
int utf8_char(const char *s, unsigned *code)
{
   const unsigned char *u = reinterpret_cast<const unsigned char *>(s);
   int len;
   unsigned c, lowest;
   if(u[0] < 0x80) {
      *code = u[0];
      return 1;
   } else if((u[0] & 0xe0) == 0xc0) {
      len = 2, c = u[0] & 0x1f, lowest = 0x80;
   } else if((u[0] & 0xf0) == 0xe0) {
      len = 3, c = u[0] & 0x0f, lowest = 0x800;
   } else if((u[0] & 0xf8) == 0xf0) {
      len = 4, c = u[0] & 0x07, lowest = 0x10000;
   } else {
      return 0;
   }
   for(int i = 1; i < len; i++) {
      if((u[i] & 0xc0) != 0x80)   // also the terminating NUL
         return 0;
      c = (c << 6) | (u[i] & 0x3f);
   }
   if(c < lowest || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff))
      return 0;
   *code = c;
   return len;
}

// C1 controls, line separators, and the characters that are not seen but change
// how the text around them is read (bidi and other format controls).
bool is_hidden_char(unsigned c)
{
   static const unsigned ranges[][2] = {
      { 0x80, 0x9f }, { 0xad, 0xad }, { 0x600, 0x605 }, { 0x61c, 0x61c }, { 0x6dd, 0x6dd }, { 0x70f, 0x70f },
      { 0x890, 0x891 }, { 0x8e2, 0x8e2 }, { 0x180e, 0x180e }, { 0x200b, 0x200f }, { 0x2028, 0x202e },
      { 0x2060, 0x206f }, { 0xfeff, 0xfeff }, { 0xfff9, 0xfffb }, { 0x110bd, 0x110bd }, { 0x110cd, 0x110cd },
      { 0x13430, 0x1343f }, { 0x1bca0, 0x1bca3 }, { 0x1d173, 0x1d17a }, { 0xe0000, 0xe007f }
   };
   for(size_t i = 0; i < sizeof(ranges) / sizeof(ranges[0]); i++) {
      if(c >= ranges[i][0] && c <= ranges[i][1])
         return true;
   }
   return false;
}

// Builds a label from whole units (a character or an escape), so that the cut
// never goes through one. The count of the operands that are not named is kept
// apart, with room reserved for it: it is never cut or left out.
class LabelBuilder {
   const SessionSlotService &sessions;
   const char *sid;
   ApiStatus status;
   xstring &out;     // without `more`
   xstring more;     // " (+N more)", or empty
   size_t more_at;   // where it goes in a label that is not cut
   size_t keep;      // the longest run of whole units that leaves room for "..." and `more`
   bool full;

   void Unit(const char *s, size_t len)
   {
      if(full)
         return;
      const size_t room = max_label_bytes - more.length();
      if(out.length() + len > room) {
         full = true;
         return;
      }
      out.append(s, len);
      if(out.length() <= room - 3)
         keep = out.length();
   }
   // Text of a client: never raw when it could be taken for something else.
   void Escaped(const char *s)
   {
      while(*s && !full) {
         unsigned c = 0;
         const int len = utf8_char(s, &c);
         xstring esc;
         if(len == 0 || c < 0x20 || c == 0x7f)
            esc.setf("\\x%02x", static_cast<unsigned>(static_cast<unsigned char>(*s)));
         else if(is_hidden_char(c))
            esc.setf("\\u{%04x}", c);
         else if(c == '"' || c == '\\')
            esc.setf("\\%c", static_cast<int>(c));
         if(esc.length() > 0)
            Unit(esc, esc.length());
         else
            Unit(s, len);
         s += len ? len : 1;
      }
   }

public:
   // `operands` is the length of the array that Operands() is called with.
   LabelBuilder(const SessionSlotService &s, const char *session_id, size_t operands, xstring &o)
      : sessions(s), sid(session_id), out(o), more_at(0), keep(0), full(false)
   {
      out.set("");
      if(operands > label_operands)
         more.setf(" (+%lu more)", static_cast<unsigned long>(operands - label_operands));
   }
   // Text of this file.
   void Word(const char *s)
   {
      while(*s)
         Unit(s++, 1);
   }
   // A text of the caller, after a space. The password is masked in the whole
   // text, before anything of it is cut or escaped.
   void Operand(const char *text, bool quoted = true)
   {
      xstring_c shown;
      const ApiStatus st = sessions.RedactForSession(sid, text, shown);
      if(!st.ok()) {
         status = st;
         return;
      }
      Word(quoted ? " \"" : " ");
      Escaped(api_nz(shown));
      if(quoted)
         Word("\"");
   }
   // The first operands of an array, and how many more there are.
   void Operands(const char *const *texts, size_t count)
   {
      for(size_t i = 0; i < count && i < label_operands; i++)
         Operand(texts[i]);
      more_at = out.length();
   }
   ApiStatus Finish()
   {
      if(full) {
         out.truncate(keep);
         out.append("...");
         out.append(more);
      } else if(more.length() > 0) {
         xstring tail;
         tail.set(out.get() + more_at);
         out.truncate(more_at);
         out.append(more);
         out.append(tail);
      }
      return status;
   }
};

} // namespace

ApiAction::ApiAction()
   : param_bytes(0)
{
   memset(&call, 0, sizeof(call));
}

ApiStatus ApiAction::StartCall(FilesystemService &fs, const lftp_api_action_t &a, const FileAccess::Path *dir,
                               bool validate_only, ApiFsOperation *out)
{
   FsStartOptions opt;
   opt.cwd = dir;
   opt.validate_only = validate_only;
   opt.owned = true;        // the operation belongs to the job that starts it
   switch(a.kind) {
   case LFTP_API_ACTION_FS_MKDIR:
      return fs.StartMkdir(a.session_id, a.params.paths, out, &opt);
   case LFTP_API_ACTION_FS_RMDIR:
      return fs.StartRmdir(a.session_id, a.params.paths, out, &opt);
   case LFTP_API_ACTION_FS_RM:
      return fs.StartRm(a.session_id, a.params.rm, out, &opt);
   case LFTP_API_ACTION_FS_MV:
      return fs.StartMv(a.session_id, a.params.mv, out, &opt);
   case LFTP_API_ACTION_FS_MMV:
      return fs.StartMmv(a.session_id, a.params.mmv, out, &opt);
   case LFTP_API_ACTION_FS_LN:
      return fs.StartLn(a.session_id, a.params.ln, out, &opt);
   case LFTP_API_ACTION_FS_CHMOD:
      return fs.StartChmod(a.session_id, a.params.chmod, out, &opt);
   case LFTP_API_ACTION_SLEEP:
      break;
   }
   return api_bad_arg("the action is not a file system action", "kind");
}

ApiStatus ApiAction::StartFs(FilesystemService &fs, ApiFsOperation *out) const
{
   if(out)
      *out = ApiFsOperation();   // as every start does, for SLEEP too
   return StartCall(fs, call, &cwd, false, out);
}

// Moves `call`, which still points into the caller's memory, to copies.
void ApiAction::CopyParameters(size_t string_bytes, size_t list_count)
{
   ActionStrings s;
   find_strings(call, &s);
   strings = new char[string_bytes];
   char *at = strings.get_non_const();
   for(int i = 0; i < s.texts; i++) {
      const size_t n = stored_bytes(*s.text[i]);
      if(!n)
         continue;   // null stays null
      memcpy(at, *s.text[i], n);
      *s.text[i] = at;
      at += n;
   }
   if(!s.list)
      return;
   list = new const char *[list_count];
   for(size_t i = 0; i < list_count; i++) {
      const size_t n = stored_bytes((*s.list)[i]);
      memcpy(at, (*s.list)[i], n);
      list[i] = at;
      at += n;
   }
   *s.list = list.get();
}

ApiStatus ApiAction::MakeLabel(const SessionSlotService &sessions)
{
   ActionStrings s;
   find_strings(call, &s);
   LabelBuilder l(sessions, session, s.count, label);
   switch(call.kind) {
   case LFTP_API_ACTION_FS_MKDIR:
      l.Word(call.params.paths.parents ? "mkdir -p" : "mkdir");
      l.Operands(call.params.paths.paths, call.params.paths.path_count);
      break;
   case LFTP_API_ACTION_FS_RMDIR:
      l.Word("rmdir");
      l.Operands(call.params.paths.paths, call.params.paths.path_count);
      break;
   case LFTP_API_ACTION_FS_RM:
      l.Word(call.params.rm.patterns ? "mrm" : "rm");
      if(call.params.rm.recursive)
         l.Word(" -r");
      l.Operands(call.params.rm.paths, call.params.rm.path_count);
      break;
   case LFTP_API_ACTION_FS_MV:
      l.Word("mv");
      l.Operand(call.params.mv.from);
      l.Operand(call.params.mv.to);
      break;
   case LFTP_API_ACTION_FS_MMV:
      l.Word("mmv");
      l.Operands(call.params.mmv.patterns, call.params.mmv.pattern_count);
      l.Operand(call.params.mmv.dest_dir);
      break;
   case LFTP_API_ACTION_FS_LN:
      l.Word(call.params.ln.symbolic ? "ln -s" : "ln");
      l.Operand(call.params.ln.target);
      l.Operand(call.params.ln.link_path);
      break;
   case LFTP_API_ACTION_FS_CHMOD:
      l.Word(call.params.chmod.recursive ? "chmod -R" : "chmod");
      l.Operand(call.params.chmod.mode, false);
      l.Operands(call.params.chmod.paths, call.params.chmod.path_count);
      break;
   case LFTP_API_ACTION_SLEEP: {
      const long long ms = call.params.sleep.duration_ms;
      xstring text;
      if(ms % 1000)
         text.setf("sleep %lldms", ms);
      else
         text.setf("sleep %llds", ms / 1000);
      l.Word(text);
      break;
   }
   }
   return l.Finish();
}

ApiStatus ApiAction::BuildSleep(const lftp_api_action_t *a, Ref<ApiAction> &made)
{
   if(api_has(a->session_id))
      return api_bad_arg("sleep takes no session", "session_id");
   const long long ms = a->params.sleep.duration_ms;
   if(ms < 0 || ms > MaxSleepMs())
      return api_bad_arg("duration_ms is negative or more than 365 days", "duration_ms");
   made = new ApiAction;
   made->call.kind = LFTP_API_ACTION_SLEEP;
   made->call.params.sleep.duration_ms = ms;
   made->param_bytes = static_cast<long long>(sizeof(ApiAction));
   return ApiStatus::Ok();
}

ApiStatus ApiAction::Build(const lftp_api_action_t *a, FilesystemService &fs, const SessionSlotService &sessions,
                           Ref<ApiAction> &made)
{
   if(!a)
      return api_bad_arg("action is required", "action");
   // Read as a number: a C caller can put any value there.
   int kind = 0;
   memcpy(&kind, &a->kind, sizeof(a->kind));

   // Only the member that the kind names is read.
   lftp_api_action_t asked;
   memset(&asked, 0, sizeof(asked));
   switch(kind) {
   case LFTP_API_ACTION_FS_MKDIR:
   case LFTP_API_ACTION_FS_RMDIR:
      asked.params.paths = a->params.paths;
      break;
   case LFTP_API_ACTION_FS_RM:
      asked.params.rm = a->params.rm;
      break;
   case LFTP_API_ACTION_FS_MV:
      asked.params.mv = a->params.mv;
      break;
   case LFTP_API_ACTION_FS_MMV:
      asked.params.mmv = a->params.mmv;
      break;
   case LFTP_API_ACTION_FS_LN:
      asked.params.ln = a->params.ln;
      break;
   case LFTP_API_ACTION_FS_CHMOD:
      asked.params.chmod = a->params.chmod;
      break;
   case LFTP_API_ACTION_SLEEP:
      return BuildSleep(a, made);
   default:
      return api_bad_arg("unknown action kind", "kind");
   }
   asked.kind = static_cast<lftp_api_action_kind_t>(kind);
   asked.session_id = a->session_id;

   const ApiStatus too_large = ApiStatus::Error(LFTP_API_ERR_PAYLOAD_TOO_LARGE,
                                                "the parameters of the action are too large", "params");
   FileAccess::Path dir;
   const ApiStatus no_dir = sessions.GetRemoteCwdPath(asked.session_id, &dir);
   // Also without a directory, so that the refusal is that of a direct start.
   ApiStatus st = StartCall(fs, asked, no_dir.ok() ? &dir : 0, true, 0);
   if(!st.ok())
      return st;
   if(!no_dir.ok())
      return no_dir;

   // The start accepted the call, so every count and pointer of it is good.
   ActionStrings s;
   find_strings(asked, &s);
   size_t string_bytes = 0;
   for(int i = 0; i < s.texts; i++)
      string_bytes += stored_bytes(*s.text[i]);
   for(size_t i = 0; i < s.count; i++)
      string_bytes += stored_bytes((*s.list)[i]);
   const size_t without_label = sizeof(ApiAction) + string_bytes + s.count * sizeof(char *)
                                + stored_bytes(asked.session_id) + stored_bytes(dir.path) + stored_bytes(dir.url);
   // A long parameter makes a label of the full length, so the bound is exact then.
   if(without_label + max_label_bytes + 1 > static_cast<size_t>(MaxParamBytes()))
      return too_large;

   made = new ApiAction;
   made->call = asked;
   made->session.set(asked.session_id);
   made->call.session_id = made->session;
   made->cwd = dir;
   made->CopyParameters(string_bytes, s.count);
   made->param_bytes = static_cast<long long>(without_label);
   return ApiStatus::Ok();
}

ApiStatus ApiAction::Create(const lftp_api_action_t *a, FilesystemService &fs, const SessionSlotService &sessions,
                            Ref<ApiAction> *out)
{
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   // *out is replaced only at the end: `a` may refer to the action it holds.
   Ref<ApiAction> made;
   ApiStatus st = Build(a, fs, sessions, made);
   if(st.ok())
      st = made->MakeLabel(sessions);
   if(!st.ok()) {
      *out = 0;
      return st;
   }
   made->param_bytes += static_cast<long long>(made->label.length() + 1);
   *out = made.borrow();
   return ApiStatus::Ok();
}

} // namespace lftp_api
