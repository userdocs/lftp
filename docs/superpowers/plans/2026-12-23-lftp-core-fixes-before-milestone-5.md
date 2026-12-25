# Core Fixes Before Milestone 5 — Plan

> **For agentic workers:** REQUIRED SUB-SKILL: superpowers:subagent-driven-development.

**Goal:** close the holes in core lftp through which a server, or a user who can create files there, makes the command line (and later the API's transfers) delete the wrong files or run commands.

**Source:** the proposal `.superpowers/drafts/before-milestone-5-security.md` (git-ignored) holds the analysis, the callers and the test ideas, by topic. It was made mostly by reading.

## Decisions of the User (2026-12-23)

"ok, yes to all except 5, for 5 we create a list we review at the end and i decide manually" (relayed by the session that ordered this work).

1. The command line gets the listing guards (topic 1, option A), on by default, with an off switch for the FISH end marker only, for servers with their own helper program.
2. `mirror -R` onto a linked target directory: with `-e` skip it with an error and go on with the rest; without `-e` follow it as today.
3. FTP and FISH refuse names with a line break. No override.
4. An FTP listing with unreadable lines: `mirror` transfers but does not delete.
5. Nothing is reported upstream. `.superpowers/drafts/upstream-reports.md` lists each bug; the user decides each entry by hand.

Topics 3 and 4 (option A each) are fixed too. Milestone 5 and Alpine are not started.

After Task 8 the user ordered a second round, Tasks 9 to 15 ("Accept all", "Accept these too"). Order: 9, 10, 13, 12, 11, 14, 15, because Milestone 5 waits for 13 and 12. The rulings and the known problems which stay as they are: `.superpowers/sdd/2026-12-23-lftp-core-fixes-before-milestone-5/progress.md`.

## Global Constraints

- Every fix starts with a test that shows the bug on the old code. A bug that cannot be reproduced is not fixed: say so in the report.
- Destructive tests run only inside the build container, below a fresh temporary directory, with a sentinel outside the tree that must survive.
- These are changes that command-line users see: name every caller checked. No other behaviour changes.
- The core rules of `AGENTS.md` apply (no exceptions/RTTI/threads, LF, GPL header on new files, both build lists).
- Tests must run in the static, modules and asan builds, and in the no-API build when they need no API code. New tests change the totals in `tools/dev/cmake-gate.sh`.
- Core error texts are translatable (`_()`) where their neighbours are.

## Tasks

### Task 1: Server names read as URLs (topic 3)

- [x] `GlobURL::GetResult` puts `./` before a wildcard match that would parse as a URL; `output_file_name` does so for the base name; `mirror` does so at its two sites. A URL the user typed keeps its meaning.
- [x] Test: `mrm *`, `mrm -r *`, `glob cat *`, `mget -E *`, `mput *`, `mrm */*`, `mirror --scan-all-first` with names `file:victim` and `bm:x`; the victims survive.

### Task 2: Line breaks in names on FISH and FTP (topic 2)

- [x] Both protocols fail the operation with "name contains a line break" before anything is sent: directory, both file names, link text, information requests, login data on FTP. `\r` and `\n` count.
- [x] The FTP send layer refuses or drops a line break as a backstop.
- [x] Test: FISH and FTP, each entry point; no command runs, no wrong file is touched.

### Task 3: `mirror --script` (topic 4; after Task 1)

- [x] One helper writes every script line. A line with a control character becomes a `#` note without the name and counts as an error. Progress messages show such characters as `?`.
- [x] Test: directory name and link text with a line break; the script run by `lftp -f` starts nothing.

### Task 4: Linked target directory in `mirror -R` (topic 1b; after Task 3)

- [x] With `-e` the directory is skipped with an error and the rest goes on; without `-e` it is followed as today.
- [x] Test on FISH and FTP: the link's target is unchanged with `-e`.

### Task 5: FISH end marker for every session (topic 1; after Task 2)

- [x] The random end marker is on by default; a listing without it is an error, never a complete listing. Boolean setting `fish:use-list-marker` (default yes) turns it off; API operations always use the marker, and the API treats the setting as Tier 2.
- [x] Test: a file name holding `### 200` and `mirror -e` download; no local file is deleted. The switch works. Manual page.

### Task 6: Link checks and doubtful entries (topic 1; after Tasks 4 and 5)

- [x] `rm -r`, `chmod -R` and a `mirror` that deletes, removes sources or changes modes check below the start path: `[ -h ]` on FISH, entries whose type is in doubt are skipped with an error on FISH and FTP. The rules move from `RemoteFsBackend` to `FileSet`; the API uses the moved ones, unchanged in effect.
- [x] The leading-space rule covers plain files for `chmod`.
- [x] Test: a forged directory line over a link with `rm -r`, `chmod -R`, `mirror -e`, `mirror --Remove-source-files`.

### Task 7: FTP listings with rejected lines (topic 1; after Task 6)

- [x] A listing with rejected lines is marked. `rm -r` and `chmod -R` do not enter or delete from it; `mirror` transfers but does not delete there, and says so.
- [x] Test: forged DOS lines in the majority, on LIST and MLSD.

### Task 8: Review and handoff

- [x] Whole-branch review, all gates, `STATUS.md`, `upstream-reports.md` complete.

### Task 9: FISH names and data with Shift_JIS, Big5, GBK

- [x] No name runs a command after its translation to `fish:charset`; a name which the charset cannot hold is refused.
- [x] Uploaded data is sent as it is, not translated.
- [x] `mirror -R -e` keeps a file which the server lists under another name than the one sent.

### Task 10: `cat bm:p/x`; a server file named `~`

- [x] A bookmark that is a plain path or points at itself gives an error, no crash.
- [x] A name `~` from a listing is a file name, never the home directory; what the user types is still expanded.

### Task 13: Reading files over FISH

- [x] `### ` in the data does not end `get`, `cat` or `quote`; a cut download is an error, and never puts lftp's marker or wrong bytes into the file.
- [x] Downloaded data is not translated.

### Task 12: Refused resume of an upload

- [x] Nothing that changes the server's file is sent before the server has accepted the position (FTP, FISH).

### Task 11: `mirror --Remove-source-files` checks with the server

- [x] A source file that was not transferred in this run is removed only after the target server has confirmed that very file.

### Task 14: `mirror --loop`

- [x] It ends without `--parallel`, and with a sub-directory in `mirror -R`.

### Task 15: `mirror --flat`

- [x] `-R --flat` does not write through a target link; `--only-missing --Remove-source-files` never removes a file which the target does not hold.

### Task 16: A directory over HTTP (WebDAV)

- [x] It is deleted only when the server has just said that it is empty; `rmdir`, `rm -r` and `mirror --Move` keep one that still has something in it, with an error.

### Task 17: A plain `rm` over HTTP

- [x] It deletes no directory, also not where an index lists one as a file (`rm -r`, `mirror -e`, `--Move`); a source that could not be removed is reported.

### Task 18: Replies of servers are checked before use

- [x] 18A: SFTP, ssh, FISH, FTP, HTTP proxies for FTP, authentication challenges: lengths, counts, addresses and line sizes.
- [ ] 18B: HTTP replies: chunk sizes, content lengths, PROPFIND documents, header sizes.
