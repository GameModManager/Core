# Conventions

## Guards (run before pushing; none of them need a build)

| Guard | Command | Enforces |
|-------|---------|----------|
| Platform abstraction ratchet | `python3 tests/platform_abstraction_scan.py --src src --baseline tests/platform_abstraction_baseline.txt` | OS-specific code (OS headers, `#ifdef` OS branches, OS path literals) lives only in `src/platform/`. The baseline may only go down; lower it when you remove a violation. |
| ModStore guard | `python3 tests/mod_store_scan.py --src src` | Only `ModStore` removes mods in `src/ui`. |
| Feature map | `python3 scripts/check_featuremap.py` | Every `docs/featuremap.md` pointer resolves. |

Native behaviour that differs per OS goes behind the `Platform` interface
(`src/platform/platform.h`) as a virtual with a neutral default, not as a branch
in UI or engine code.

## Commits

- One fix per commit, scoped per [`../CONTRIBUTING.md`](../CONTRIBUTING.md).
- Commit messages and PR text carry no AI attribution trailers and no session
  links.
- Push to `main` only when asked; do not rewrite published history.

## CI and tests

- Builds are manual (`build-linux.yml` is `workflow_dispatch` / `workflow_call`
  only) because a build takes about 7 minutes. Run one after a meaningful batch
  of work, not per push.
- CI builds the app only. Tests are off by default (`GMM_BUILD_TESTS`); run them
  locally with `-DGMM_BUILD_TESTS=ON` and `ctest`.
- Release signing: see "Updates" in
  [`architecture-notes.md`](architecture-notes.md).

## Code principles

- Unify, simplify, deduplicate: one thing handles one thing and does it well.
  Before adding a helper, look for the existing one.
- No new UI-thread blocking: file walks, network and process waits go to the
  thread pool and marshal results back.
- A new invariant gets a guard or a test, not only a comment.
- Prefer fixing a class of bug in one shared place over patching each caller.

## Review documents

Each finding is a `###` heading with **Problem**, **Solution** and **Why this
is the best option** (simpler, unified, faster, no new bugs or attack surface,
less duplication). Fixed items are removed or marked, never left crossed out.
