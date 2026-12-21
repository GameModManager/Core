# Architecture notes

Invariants and non-obvious structure, by subsystem. Update when one changes.

## Layering
`src/platform` is the lowest layer. `src/engine` is Qt-light logic, `src/ui`
is `namespace ui` widgets and controllers, `src/app` wires startup.

## Mod list (UI)
- `ModListController` owns `ModActions` and `ModStore`.
- `ModStore` is the only code that removes mods (`remove(ids)`); it refuses
  while the game runs, except for separators.
- Selection is resolved to ids once (`ModActions::selected_mod_ids()`); actions
  take ids, not rows. `ModList::row_of(id)` is a verified id-to-row cache.

## Load order
- Persisted in one file: `<mods_dir>/.gmm_priorities` (`engine::PriorityStore`,
  TSV `id<TAB>prio`, header `#gmm-priorities<TAB>1`, atomic write).
- Readers take the stored value and fall back to `meta.ini`.
- `ModListController::sync_priorities()` is debounced (400 ms) and runs on the
  thread pool; `sync_priorities_now()` blocks and is used at launch, game exit
  and shutdown. Reorders emit one `dataChanged` span.

## Deploy
- Ledger v2 (`engine::DeployLedger`): `LedgerEntry` / `TargetState`.
  `last_deploy_failures()` reports per-target failures to the UI.
- `backup_original` parks a re-created original under
  `Original_Files/_drift/<stamp>/` instead of failing.
- A deploy that persists after a failed launch is by design.

## Instance lock
`engine::InstanceLock` (`<instance_root>/.gmm.lock`) serialises operations that
rewrite deploy state across processes: launch preparation, Deploy Management
redeploy/remove, headless profile apply. Waits 5 s then refuses with a busy
reason. Not held while the game runs. Game-exit undeploy and mod install/remove
are not covered yet.

## Launch
- `LaunchResult::error` crosses the fork pipe as a fixed `char error[512]`.
- `prepare_launch_params` blocks the launch (with a reason) on an unreadable
  `instance.toml`, a missing game directory or a staging failure; the CLI
  headless launcher honours that too.
- One argument splitter: `engine::split_launch_arguments` (POSIX
  double-quote rules). `engine::is_windows_executable()` decides Wine/Proton.

## NXM / URL IPC
`src/ui/nxm/nxm_ipc.cpp`: newline-framed and acknowledged (`ok\n`). The socket
is in the runtime dir when the path is under 100 bytes.

## Updates (app self-update)
- Feed: GitHub releases. `fetch_update_info` picks the single asset for this
  platform and architecture and finds `<asset>.sig`.
- `engine/update/update_signature.*`: Ed25519 verify; the public key is compiled
  in (`-DGMM_UPDATE_PUBLIC_KEY`, 64 hex). Empty key verifies nothing, so
  installs stay off.
- `engine/update/update_download.*`: the only fetch path. Signature first,
  private `0700` staging dir, verify, delete everything on failure.
- Per platform: macOS (mount read-only in staging, `ditto`, rename swap with
  rollback), AppImage (copy beside `$APPIMAGE`, rename over it), Windows off
  until an installer with a silent-install command exists.
- `engine/update/update_offer.h`: skip-this-version and 24 h cadence.
  `ui/update/`: `UpdateController` (check off-thread, install with progress,
  restart) and `UpdateDialog` (Download and Restart / Skip This Version /
  Cancel, or Open Release Page when the build cannot install).
- Release workflow signs assets with secret `UPDATE_SIGNING_KEY`; the Linux
  build reads variable `UPDATE_PUBLIC_KEY`.

## Icons
`IconManager` resolves keys through override pack, bundled asset, platform
native names (`Platform::native_icon_names`, SF Symbols on macOS), desktop
theme, base pack, standard icon.

## Security posture (verified)
Archive extraction guards traversal and never creates symlinks; downloads are
https-only with limited redirects and no TLS bypass; secrets live in the OS
keyring (QtKeychain), the XOR file keyring is read-only legacy migration.
