@AGENTS.md

## Current Handoff State
@docs/superpowers/STATUS.md

## Model & Effort Routing

The main session orchestrates on Opus at medium effort (`.claude/settings.json`). Start each dispatch at the cheapest row that fits and escalate on evidence. This table is the explicit instruction to pass `model` and `effort` on Agent calls; it overrides model advice and `general-purpose` agent types in skill templates.

| Work | Agent | Model / effort |
| :--- | :--- | :--- |
| Build, test, sanitizer, lint gates | none: run `bash tools/dev/verify.sh` | no model |
| One small edit or lookup you already have context for | none: do it inline | session |
| Locate code across many files | `Explore` | haiku / medium (default) |
| Transcription: brief contains the code, or a 1-2 file mechanical fix | `lftp-implementer` | haiku / high |
| Normal task: clear brief, several files | `lftp-implementer` | sonnet / medium (default) |
| Hard task: async/`SMTask` lifetimes, C ABI ownership, core `lftp` changes | `lftp-implementer` | sonnet / high |
| Task review | `lftp-reviewer` | sonnet / high (default) |
| Scoped re-review of a small fix | `lftp-reviewer` | sonnet / medium |
| Review touching `ApiPolicy`, redaction, path confinement, auth or HTTP parsing | `lftp-reviewer` | opus / high |
| Final milestone review | `lftp-reviewer` | opus / high (fable / high for Milestones 7-8) |

- **Escalate one step** (haiku/high → sonnet/medium → sonnet/high → opus/medium → opus/high) after BLOCKED, the same gate failing twice, or a third fix round. Do not retry the same tier with the same information. Return to the table's row for the next task.
- `xhigh`, `max`, and `fable` outside the row above need the user's request.
- **Start a fresh agent for every fix round and re-review**, including rounds 1-3 where skill templates say to resume. Write the findings to a fix brief and pass its path plus the report and diff paths. Resume an agent only to answer its question or for a quick correction within 5 minutes: a resumed agent reloads its whole history.
- Split a task whose brief creates more than about ten public methods into sequential dispatches that each commit; review the combined diff once.
- Pass file paths, not pasted content. Use `/clear` between milestones; the ledger and `STATUS.md` hold the state.
