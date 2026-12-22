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
0a. N9: recover a running game session from OS state (supervisor argv + cgroup name) on start (most serious open item).
0. Extend the instance lock to game-exit undeploy and mod install/remove.
1. [`reviews/round-2.md`](reviews/round-2.md) N3: Statistics tab freezes the UI
   (single pass, thread pool). Deprioritised by the maintainer for now.
2. N8: delete the dead install-time deploy plumbing.
3. N4: `modl://` provider should refuse loopback and private addresses.
3. Not yet audited: Windows platform layer, Nexus update check, LoversLab
   auth, Python plugin host trust model, downloads-tab directory scans.

## Known red
- `scripts/check_featuremap.py` fails on `main` (3+ pointers that no longer
  resolve as baselined, e.g. rows 15, 24, U071). Fix the pointers or re-baseline.

## Needs the maintainer
- To enable app auto-install: create the Ed25519 key, set secret
  `UPDATE_SIGNING_KEY` and variable `UPDATE_PUBLIC_KEY` (commands in
  `reviews/round-2.md`, N1).
- The updater install paths have not been run end to end (no release exists).

## Open leftovers from round 1
Lock directory for NXM IPC, ledger consistency check, eager undeploy of stale
entries, MimeApps handling, a few smaller items. Re-derive from a fresh review
rather than trusting this list.
