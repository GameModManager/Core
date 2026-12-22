# State

Last updated: 2026-12-21.

## Done recently
- Round-1 review: resolved.
- Mod list: ModStore, id-based actions, one-file priority store, debounced
  off-thread sync.
- Launch error reporting, argument splitter, deploy ledger v2.
- App updater: Ed25519 verification, verified download, macOS and AppImage
  install, skip-version policy, update dialog. Windows install still off.
- Icon manager: SF Symbols mapping moved behind the `Platform` adaptor.

## Next
Open work is in Jira (project KAN); query it instead of this file:
KAN-1 overlay whiteouts/opaque dirs persist in Overwrite (high), KAN-2 stats
tab freeze, KAN-3 modl private hosts, KAN-4 dead deploy plumbing, KAN-5 extend
the instance lock, KAN-6 updater key/e2e/Windows, KAN-7 featuremap guard.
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
