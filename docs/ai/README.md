# AI working notes

Knowledge kept on disk so it survives between sessions and prompts, instead of
living in a conversation's context. Nothing here is user documentation; user
and contributor docs are in the parent folder.

## Protocol

1. **Start of a session:** read [`state.md`](state.md), then only the file the
   task needs ([`conventions.md`](conventions.md) before changing code,
   [`architecture-notes.md`](architecture-notes.md) before touching a subsystem
   it covers).
2. **During work:** when a decision, invariant or finding would otherwise have
   to be re-discovered, write it to the matching file in the same change.
3. **End of a session or a big step:** update `state.md` (what is done, what is
   next). Keep it short; delete finished items rather than striking them out.
4. **Never store** secrets, tokens, personal data or conversation/session links.
   This repository is public.

## Tracking

Open problems are tracked as individual Jira issues in project **KAN**
(https://gicasamadau.atlassian.net/jira/software/projects/KAN/boards/1), one
issue per problem with Problem / Solution / Why. Do not add new findings to
`reviews/round-2.md`; it is frozen history. Reference the KAN key in commits.

## Files

| File | Holds |
|------|-------|
| [`state.md`](state.md) | Current status, next steps, known open items |
| [`conventions.md`](conventions.md) | Rules a change must follow: layering guards, commits, CI, code principles |
| [`architecture-notes.md`](architecture-notes.md) | How the subsystems fit together and which invariants hold |
| [`reviews/`](reviews/) | Review rounds (findings, status) and [`coverage.md`](reviews/coverage.md), the map of which files have actually been read |

Keep each file focused: one thing per file, no duplicated facts (link instead).
