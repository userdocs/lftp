---
name: lftp-dev-workflow
description: Executes the lftp native API build, 5-way verification matrix (static, modular, without-api, ASan+UBSan, clang-tidy), userdocs Git authorship gate, and cross-agent STATUS.md handoff procedure. Use whenever building, testing, committing, or handing off work in this repository.
---

# `lftp` Native API Development & Handoff Workflow (Claude Code Entrypoint)

To keep a single source of truth across Gemini and Claude Code without Windows-fragile Git symlinks, all workflow instructions live in:

- `.agents/skills/lftp-dev-workflow/SKILL.md`

Read `.agents/skills/lftp-dev-workflow/SKILL.md` immediately and follow every step verbatim.
