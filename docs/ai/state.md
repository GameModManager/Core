# State

Last updated: 2026-12-28.

## Plugin API v3 (branch `plugin-api-v3` in Core, ABI, Plugins)
The maintainer wants the whole API finished before anything else (store page
included). Status: "What works today" in `../design/plugin-api-v3.md`.
Order: installers and file mappers into the app; game features, plugin settings
and enable UI, requirement warnings; v2-only interfaces (section 4.3); Nexus
bridge; separator-overhaul widget names; Python.

## Done recently
- Round-1 review: resolved.
- Mod list: ModStore, id-based actions, one-file priority store, debounced
  off-thread sync.
- Launch error reporting, argument splitter, deploy ledger v2.
- App updater: Ed25519 verification, verified download, macOS and AppImage
  install, skip-version policy, update dialog. Windows install still off.
- Icon manager: SF Symbols mapping moved behind the `Platform` adaptor.

## Next
Open work is in GitHub issues; query them instead of this file. At the time of
writing: #476 overlay whiteouts/opaque dirs persist in Overwrite (high), #477
stats tab freeze, #478 modl private hosts, #479 dead deploy plumbing, #480
extend the instance lock, #481 updater key/e2e/Windows, #482 featuremap guard.
Not yet audited: see `reviews/coverage.md`. Current focus: Linux/MO2 parity.
N9 (session recovery) was reviewed and dropped by the maintainer.

## Needs the maintainer
- To enable app auto-install: create the Ed25519 key, set secret
  `UPDATE_SIGNING_KEY` and variable `UPDATE_PUBLIC_KEY` (commands in
  `reviews/round-2.md`, N1).
- The updater install paths have not been run end to end (no release exists).

## Open leftovers from round 1
Lock directory for NXM IPC, ledger consistency check, eager undeploy of stale
entries, MimeApps handling, a few smaller items. Re-derive from a fresh review
rather than trusting this list.
